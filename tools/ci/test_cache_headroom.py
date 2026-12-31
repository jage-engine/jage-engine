#!/usr/bin/env python3
"""Pins sweep/check headroom separation, single-run growth bounds and cache isolation in check_test_caches.py (manual 01, "User caches")."""
from __future__ import annotations

import os
import pathlib
import subprocess
import sys
import time

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import check_test_caches  # type: ignore[import-not-found]
import test_temp  # type: ignore[import-not-found]

try:
    import fcntl
except ImportError:  # Windows
    fcntl = None  # type: ignore[assignment]


def _write_bytes(path: pathlib.Path, size: int) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"a" * size)


def _write_sparse(path: pathlib.Path, size: int) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("wb") as f:
        f.truncate(size)


def _age_tree(path: pathlib.Path, when: float) -> None:
    for walk_root, dirs, files in os.walk(path, topdown=False):
        for name in (*files, *dirs):
            os.utime(pathlib.Path(walk_root) / name, (when, when))
    os.utime(path, (when, when))


def _is_within(path: pathlib.Path, root: pathlib.Path) -> bool:
    try:
        return os.path.commonpath([str(root.resolve()), str(path.resolve())]) == str(root.resolve())
    except ValueError:
        return False


def _flag_value(args: list[str], flag: str) -> str | None:
    for i, a in enumerate(args):
        if a == flag and i + 1 < len(args):
            return args[i + 1]
    return None


def _run_cache_cli(
    script: pathlib.Path,
    args: list[str],
    root: pathlib.Path,
    env: dict[str, str],
    failures: list[str],
) -> subprocess.CompletedProcess[str]:
    before = len(failures)
    if "--sweep" in args:
        for flag in ("--darwin-cache-dir", "--user-cache-dir", "--native-work-dir"):
            val = _flag_value(args, flag)
            if not val:
                failures.append(f"--sweep call omitted {flag}: {args}")
            elif not _is_within(pathlib.Path(val), root):
                failures.append(f"--sweep {flag}={val} is outside temp root {root}")
    elif "--disk-floor" in args:
        val = _flag_value(args, "--darwin-cache-dir")
        if not val:
            failures.append(f"--disk-floor call omitted --darwin-cache-dir: {args}")
        elif not _is_within(pathlib.Path(val), root):
            failures.append(f"--disk-floor --darwin-cache-dir={val} is outside temp root {root}")
    elif "--snapshot" in args or "--check" in args:
        mode = "--snapshot" if "--snapshot" in args else "--check"
        for flag in (mode, "--darwin-cache-dir"):
            val = _flag_value(args, flag)
            if not val:
                failures.append(f"{mode} call omitted {flag}: {args}")
            elif not _is_within(pathlib.Path(val), root):
                failures.append(f"{mode} {flag}={val} is outside temp root {root}")
    else:
        failures.append(f"cache CLI call has no recognised mode (--sweep/--snapshot/--check/--disk-floor): {args}")
    if len(failures) != before:
        return subprocess.CompletedProcess(
            [sys.executable, "-X", "utf8", "-I", str(script), *args],
            1,
            stdout="guard blocked subprocess\n",
        )
    return subprocess.run(
        [sys.executable, "-X", "utf8", "-I", str(script), *args],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        check=False,
    )


def _extract_nightly_j_block(nightly_script: pathlib.Path) -> str:
    lines = nightly_script.read_text(encoding="utf-8").splitlines()
    start = None
    end = None
    for i, line in enumerate(lines):
        if start is None and line.strip() == "CACHE_CHECK_ARGS=()":
            start = i
        elif start is not None and line.strip() == "fi":
            end = i
            break
    if start is None or end is None:
        return ""
    return "\n".join(lines[start : end + 1])


def _parse_nightly_j_args(block: str, ctest_args: list[str]) -> list[str]:
    snippet = block + '\nfor x in ${CACHE_CHECK_ARGS[@]+"${CACHE_CHECK_ARGS[@]}"}; do printf "%s\\n" "$x"; done\n'
    res = subprocess.run(
        ["bash", "-c", snippet, "_", *ctest_args],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        check=False,
    )
    if res.returncode != 0:
        return [f"__bash_error__:{res.returncode}:{res.stdout.strip()}"]
    return [line for line in res.stdout.splitlines() if line]


def _check_nightly_args(failures: list[str], want_j3: list[str]) -> None:
    nightly = SCRIPT_DIR / "nightly-test.sh"
    if not nightly.is_file() and not (SCRIPT_DIR.parent / "internal").is_dir():
        return
    j_block = _extract_nightly_j_block(nightly)
    if not j_block:
        failures.append("could not locate CACHE_CHECK_ARGS block in nightly-test.sh")
    else:
        got_j3_split = _parse_nightly_j_args(j_block, ["-R", "^renderer\\.", "-j", "3"])
        got_j3_joined = _parse_nightly_j_args(j_block, ["-j3"])
        got_j1 = _parse_nightly_j_args(j_block, ["-j", "1"])
        got_none = _parse_nightly_j_args(j_block, [])
        if got_j3_split != want_j3 or got_j3_joined != want_j3 or got_j1 != [] or got_none != []:
            failures.append(
                f"nightly-test.sh -j parsing mismatch: split={got_j3_split} joined={got_j3_joined} j1={got_j1} none={got_none}"
            )


def _sweep_args(root: pathlib.Path, darwin_dir: pathlib.Path, *extra: str) -> list[str]:
    return [
        "--sweep",
        "--darwin-cache-dir",
        str(darwin_dir),
        "--user-cache-dir",
        str(root / "isolated-user-cache"),
        "--native-work-dir",
        str(root / "isolated-native-work"),
        *extra,
    ]


def run_cases(script: pathlib.Path) -> list[str]:
    failures: list[str] = []
    if fcntl is None:
        print("test_cache_headroom: skipped (flock unavailable on this platform)")
        return failures

    with test_temp.temp_dir("jage-cache-headroom") as root:
        # Sentinel in a separate cache dir pointed at by JAGE_USER_CACHE_DIR: must stay untouched across all sweeps.
        sentinel_cache = root / "sentinel-user-cache"
        sentinel_entry = sentinel_cache / "jage" / "native" / "jage2021sentinel00000000"
        sentinel_entry.mkdir(parents=True, exist_ok=True)
        sentinel_done = sentinel_entry / "done"
        sentinel_done.write_bytes(b"keep")
        old_t = time.time() - 40 * 86400.0
        os.utime(sentinel_done, (old_t, old_t))
        os.utime(sentinel_entry, (old_t, old_t))
        env = dict(os.environ)
        env["JAGE_USER_CACHE_DIR"] = str(sentinel_cache)

        # 1. Unvalidated class starting just under cap (9000 B < 10485 B for 0.01 MiB cap) + 4000 B warm run.
        d1 = root / "unval"
        snap1 = root / "snap1.json"
        cls1 = d1 / "de.silentfuture.jage-test.jage-renderer-tests" / "com.apple.metal" / "32024"
        _write_bytes(cls1 / "libraries.data", 9000)
        r_sweep = _run_cache_cli(script, _sweep_args(root, d1, "--unvalidated-cap-mib", "0.01"), root, env, failures)
        if r_sweep.returncode != 0:
            failures.append(f"unvalidated sweep exited {r_sweep.returncode}: {r_sweep.stdout.strip()}")
        if "WARNING:" in r_sweep.stdout:
            failures.append(f"unvalidated stale-headroom sweep emitted unexpected warning: {r_sweep.stdout.strip()}")
        r_snap = _run_cache_cli(script, ["--snapshot", str(snap1), "--darwin-cache-dir", str(d1)], root, env, failures)
        if r_snap.returncode != 0:
            failures.append(f"unvalidated snapshot exited {r_snap.returncode}: {r_snap.stdout.strip()}")
        cur = (cls1 / "libraries.data").stat().st_size if (cls1 / "libraries.data").exists() else 0
        _write_bytes(cls1 / "libraries.data", cur + 4000)
        r_chk = _run_cache_cli(
            script, ["--check", str(snap1), "--darwin-cache-dir", str(d1), "--unvalidated-cap-mib", "0.01"], root, env, failures
        )
        if r_chk.returncode != 0:
            failures.append(f"unvalidated pre-cap + warm run failed --check: {r_chk.stdout.strip()}")

        # 2. Unstable keys: single-run growth exceeding warm budget (6000 B > 5242 B) is trimmed and warned about by --check even under total cap (10485 B).
        d2 = root / "unstable"
        snap2 = root / "snap2.json"
        cls2 = d2 / "de.silentfuture.jage-test.jage-renderer-tests" / "com.apple.metal" / "32024"
        d2.mkdir(parents=True, exist_ok=True)
        _run_cache_cli(script, ["--snapshot", str(snap2), "--darwin-cache-dir", str(d2)], root, env, failures)
        _write_bytes(cls2 / "libraries.data", 6000)
        r_unst = _run_cache_cli(
            script, ["--check", str(snap2), "--darwin-cache-dir", str(d2), "--unvalidated-cap-mib", "0.01"], root, env, failures
        )
        if r_unst.returncode != 0:
            failures.append(f"unstable-keys single-run growth > warm budget must trim and pass --check: {r_unst.stdout.strip()}")
        elif r_unst.stdout.count("WARNING:") != 1 or "trimmed" not in r_unst.stdout or (cls2 / "libraries.data").exists():
            failures.append(f"unstable-keys check did not warn once and trim the folder: {r_unst.stdout.strip()}")

        # 3. _ShaderValidation class starting just under cap (9000 B < 10485 B) + 4000 B warm run.
        d3 = root / "val"
        snap3 = root / "snap3.json"
        cls3 = d3 / "de.silentfuture.jage-test.jage-renderer-tests" / "com.apple.metal" / "32024_ShaderValidation"
        _write_bytes(cls3 / "libraries.data", 9000)
        r_sweep3 = _run_cache_cli(script, _sweep_args(root, d3, "--validated-cap-mib", "0.01"), root, env, failures)
        if r_sweep3.returncode != 0:
            failures.append(f"validated sweep exited {r_sweep3.returncode}: {r_sweep3.stdout.strip()}")
        _run_cache_cli(script, ["--snapshot", str(snap3), "--darwin-cache-dir", str(d3)], root, env, failures)
        cur3 = (cls3 / "libraries.data").stat().st_size if (cls3 / "libraries.data").exists() else 0
        _write_bytes(cls3 / "libraries.data", cur3 + 4000)
        r_chk3 = _run_cache_cli(
            script, ["--check", str(snap3), "--darwin-cache-dir", str(d3), "--validated-cap-mib", "0.01"], root, env, failures
        )
        if r_chk3.returncode != 0:
            failures.append(f"validated pre-cap + warm run failed --check: {r_chk3.stdout.strip()}")

        # 4. Aggregate cache starting just under cap (18000 B < 20971 B for 0.02 MiB cap) + 4500 B warm run.
        d4 = root / "agg"
        snap4 = root / "snap4.json"
        a_dir = d4 / "de.silentfuture.jage-test.older" / "com.apple.metal" / "32024"
        b_dir = d4 / "de.silentfuture.jage-test.newer" / "com.apple.metal" / "32024"
        _write_bytes(a_dir / "libraries.data", 9000)
        _write_bytes(b_dir / "libraries.data", 9000)
        os.utime(a_dir / "libraries.data", (1_000_000, 1_000_000))
        os.utime(d4 / "de.silentfuture.jage-test.older", (1_000_000, 1_000_000))
        r_sweep4 = _run_cache_cli(
            script,
            _sweep_args(root, d4, "--unvalidated-cap-mib", "0.02", "--validated-cap-mib", "0.02", "--aggregate-cap-mib", "0.02"),
            root,
            env,
            failures,
        )
        if r_sweep4.returncode != 0:
            failures.append(f"aggregate sweep exited {r_sweep4.returncode}: {r_sweep4.stdout.strip()}")
        _run_cache_cli(script, ["--snapshot", str(snap4), "--darwin-cache-dir", str(d4)], root, env, failures)
        c_dir = d4 / "de.silentfuture.jage-test.jage-renderer-tests" / "com.apple.metal" / "32024"
        _write_bytes(c_dir / "libraries.data", 4500)
        r_chk4 = _run_cache_cli(
            script,
            [
                "--check",
                str(snap4),
                "--darwin-cache-dir",
                str(d4),
                "--unvalidated-cap-mib",
                "0.02",
                "--validated-cap-mib",
                "0.02",
                "--aggregate-cap-mib",
                "0.02",
            ],
            root,
            env,
            failures,
        )
        if r_chk4.returncode != 0:
            failures.append(f"aggregate pre-cap + warm run failed --check: {r_chk4.stdout.strip()}")

        # 5. Flagless defaults: constants match the cache budgets and a flagless sweep/snapshot/check cycle succeeds cleanly.
        if (
            check_test_caches.DEFAULT_UNVALIDATED_WARM_MIB != 256
            or check_test_caches.DEFAULT_UNVALIDATED_CAP_MIB != 512
            or check_test_caches.DEFAULT_VALIDATED_WARM_MIB != 1280
            or check_test_caches.DEFAULT_VALIDATED_CAP_MIB != 2560
            or check_test_caches.DEFAULT_AGGREGATE_CAP_MIB != 5376
            or check_test_caches.DEFAULT_AGGREGATE_HEADROOM_MIB != 2464
        ):
            failures.append("flagless default constants drifted from the test cache budgets")
        d5 = root / "defaults"
        snap5 = root / "snap5.json"
        cls5 = d5 / "de.silentfuture.jage-test.jage-renderer-tests" / "com.apple.metal" / "32024"
        _write_bytes(cls5 / "libraries.data", 4096)
        r_sw5 = _run_cache_cli(script, _sweep_args(root, d5), root, env, failures)
        if r_sw5.returncode != 0 or "classes_reset=0" not in r_sw5.stdout or "warnings=0" not in r_sw5.stdout:
            failures.append(f"flagless default sweep unexpected result: {r_sw5.stdout.strip()}")
        _run_cache_cli(script, ["--snapshot", str(snap5), "--darwin-cache-dir", str(d5)], root, env, failures)
        _write_bytes(cls5 / "libraries.data", 8192)
        r_ck5 = _run_cache_cli(script, ["--check", str(snap5), "--darwin-cache-dir", str(d5)], root, env, failures)
        if r_ck5.returncode != 0:
            failures.append(f"flagless default check failed: {r_ck5.stdout.strip()}")

        # 6. Exact-S retention: total == S (5243 B for 0.01 MiB cap: C=10485, W=5242, S=5243) stays kept, +W ends at C and passes.
        d6 = root / "exact-s"
        snap6 = root / "snap6.json"
        cls6 = d6 / "de.silentfuture.jage-test.jage-renderer-tests" / "com.apple.metal" / "32024"
        _write_bytes(cls6 / "libraries.data", 5243)
        r_sw6 = _run_cache_cli(script, _sweep_args(root, d6, "--unvalidated-cap-mib", "0.01"), root, env, failures)
        if r_sw6.returncode != 0 or "classes_reset=0" not in r_sw6.stdout or not (cls6 / "libraries.data").exists():
            failures.append(f"exact-S cache was not retained by sweep: {r_sw6.stdout.strip()}")
        _run_cache_cli(script, ["--snapshot", str(snap6), "--darwin-cache-dir", str(d6)], root, env, failures)
        _write_bytes(cls6 / "libraries.data", 5243 + 5242)
        r_ck6 = _run_cache_cli(
            script, ["--check", str(snap6), "--darwin-cache-dir", str(d6), "--unvalidated-cap-mib", "0.01"], root, env, failures
        )
        if r_ck6.returncode != 0:
            failures.append(f"exact-S + W run failed --check: {r_ck6.stdout.strip()}")

        # 7. Overflow-shard eviction bringing total to <= S keeps primary intact without class reset.
        d7 = root / "overflow-to-s"
        snap7 = root / "snap7.json"
        cls7 = d7 / "de.silentfuture.jage-test.jage-renderer-tests" / "com.apple.metal" / "32024"
        _write_bytes(cls7 / "libraries.data", 4000)
        _write_bytes(cls7 / "libraries1.data", 3000)
        r_sw7 = _run_cache_cli(script, _sweep_args(root, d7, "--unvalidated-cap-mib", "0.01"), root, env, failures)
        if (
            r_sw7.returncode != 0
            or "overflow_removed=1" not in r_sw7.stdout
            or "classes_reset=0" not in r_sw7.stdout
            or (cls7 / "libraries1.data").exists()
            or not (cls7 / "libraries.data").exists()
        ):
            failures.append(f"overflow-to-S sweep did not retain primary after shard eviction: {r_sw7.stdout.strip()}")
        _run_cache_cli(script, ["--snapshot", str(snap7), "--darwin-cache-dir", str(d7)], root, env, failures)
        _write_bytes(cls7 / "libraries.data", 4000 + 4000)
        r_ck7 = _run_cache_cli(
            script, ["--check", str(snap7), "--darwin-cache-dir", str(d7), "--unvalidated-cap-mib", "0.01"], root, env, failures
        )
        if r_ck7.returncode != 0:
            failures.append(f"overflow-to-S post-run check failed: {r_ck7.stdout.strip()}")

        # 8. CLI wrapper guard short-circuits before running the subprocess whenever a path flag is omitted or outside root.
        guard_marker = root / "guard-marker"
        trap_script = root / "trap.py"
        trap_script.write_text(
            f"import pathlib; pathlib.Path({str(guard_marker)!r}).write_text('ran', encoding='utf-8')\n",
            encoding="utf-8",
        )
        outside_path = root.parent / "outside-snap.json"
        for bad_args in (
            ["--sweep"],
            ["--snapshot", str(root / "s.json")],
            ["--check", str(outside_path), "--darwin-cache-dir", str(d1)],
        ):
            guard_errs: list[str] = []
            r_bad = _run_cache_cli(trap_script, bad_args, root, env, guard_errs)
            if r_bad.returncode == 0 or not guard_errs or guard_marker.exists():
                failures.append(f"CLI guard did not short-circuit {bad_args}: rc={r_bad.returncode} errs={guard_errs} ran={guard_marker.exists()}")

        # 9. Parallel -j N bounds: nightly-test.sh parses -j 3 into --unvalidated-warm-mib 384 --unvalidated-cap-mib 640;
        #    flagless --sweep (S = 256 MiB) + --check with those flags accepts +384 MiB from S and rejects +385 MiB.
        j3 = ["--unvalidated-warm-mib", "384", "--unvalidated-cap-mib", "640"]
        _check_nightly_args(failures, j3)
        mib = 1024 * 1024
        d8 = root / "parallel-j3"
        snap8 = root / "snap8.json"
        cls8 = d8 / "de.silentfuture.jage-test.jage-renderer-tests" / "com.apple.metal" / "32024"
        _write_sparse(cls8 / "libraries.data", 256 * mib)
        r_sw8 = _run_cache_cli(script, _sweep_args(root, d8), root, env, failures)
        if r_sw8.returncode != 0 or "classes_reset=0" not in r_sw8.stdout or not (cls8 / "libraries.data").exists():
            failures.append(f"-j 3 flagless sweep did not retain S=256 MiB: {r_sw8.stdout.strip()}")
        _run_cache_cli(script, ["--snapshot", str(snap8), "--darwin-cache-dir", str(d8)], root, env, failures)
        _write_sparse(cls8 / "libraries.data", (256 + 384) * mib)
        r_ck8_ok = _run_cache_cli(
            script, ["--check", str(snap8), "--darwin-cache-dir", str(d8), *j3], root, env, failures
        )
        if r_ck8_ok.returncode != 0:
            failures.append(f"-j 3 +384 MiB from S=256 MiB failed --check: {r_ck8_ok.stdout.strip()}")
        _write_sparse(cls8 / "libraries.data", (256 + 385) * mib)
        r_ck8_bad = _run_cache_cli(
            script, ["--check", str(snap8), "--darwin-cache-dir", str(d8), *j3], root, env, failures
        )
        if (
            r_ck8_bad.returncode != 0
            or r_ck8_bad.stdout.count("WARNING:") != 1
            or "(cap 640.00 MiB)" not in r_ck8_bad.stdout
            or (cls8 / "libraries.data").exists()
        ):
            failures.append(f"-j 3 +385 MiB from S=256 MiB was not trimmed with one warning: {r_ck8_bad.stdout.strip()}")
        # Growth-only bound from empty: +385 MiB <= 640 MiB cap is trimmed and warned about on single-run growth > 384 MiB.
        d8b = root / "parallel-j3-growth"
        snap8b = root / "snap8b.json"
        cls8b = d8b / "de.silentfuture.jage-test.jage-renderer-tests" / "com.apple.metal" / "32024"
        d8b.mkdir(parents=True, exist_ok=True)
        _run_cache_cli(script, ["--snapshot", str(snap8b), "--darwin-cache-dir", str(d8b)], root, env, failures)
        _write_sparse(cls8b / "libraries.data", 385 * mib)
        r_ck8b = _run_cache_cli(
            script, ["--check", str(snap8b), "--darwin-cache-dir", str(d8b), *j3], root, env, failures
        )
        if r_ck8b.returncode != 0 or r_ck8b.stdout.count("WARNING:") != 1 or (cls8b / "libraries.data").exists():
            failures.append(f"-j 3 growth-only +385 MiB was not trimmed with one warning: {r_ck8b.stdout.strip()}")

        # 10. The test game's folder (com.jage-test-game.*) counts into the aggregate and goes first when it is the oldest; the warm run after the sweep passes.
        d10 = root / "test-game"
        snap10 = root / "snap10.json"
        game10 = d10 / "com.jage-test-game.jage-test-game" / "com.apple.metal" / "32024"
        exe10 = d10 / "de.silentfuture.jage-test.jage-renderer-tests" / "com.apple.metal" / "32024"
        _write_bytes(game10 / "libraries.data", 9000)
        _write_bytes(exe10 / "libraries.data", 9000)
        _age_tree(d10 / "com.jage-test-game.jage-test-game", 1_000_000)
        cap10 = ["--unvalidated-cap-mib", "0.02", "--validated-cap-mib", "0.02", "--aggregate-cap-mib", "0.02"]
        r_sweep10 = _run_cache_cli(script, _sweep_args(root, d10, *cap10), root, env, failures)
        if (
            r_sweep10.returncode != 0
            or "aggregate_evicted=1" not in r_sweep10.stdout
            or "game_folders=1" not in r_sweep10.stdout
            or (game10 / "libraries.data").exists()
            or not (exe10 / "libraries.data").exists()
        ):
            failures.append(f"test-game folder was not the first the aggregate sweep emptied: {r_sweep10.stdout.strip()}")
        _run_cache_cli(script, ["--snapshot", str(snap10), "--darwin-cache-dir", str(d10)], root, env, failures)
        _write_bytes(game10 / "libraries.data", 14000)
        r_chk10 = _run_cache_cli(script, ["--check", str(snap10), "--darwin-cache-dir", str(d10), *cap10], root, env, failures)
        if r_chk10.returncode == 0 or "aggregate de.silentfuture.jage-test.* Metal cache" not in r_chk10.stdout or "built games 0.01 MiB" not in r_chk10.stdout:
            failures.append(f"test game growth over the aggregate cap was not reported with the games' share: {r_chk10.stdout.strip()}")

        # 11. Disk floor: a floor the volume cannot meet refuses and names the largest Metal cache folder; a floor of 0 passes.
        r_floor_bad = _run_cache_cli(script, ["--disk-floor", "--floor-gib", "1000000000", "--darwin-cache-dir", str(d10)], root, env, failures)
        if (
            r_floor_bad.returncode != 1
            or "disk floor:" not in r_floor_bad.stdout
            or "com.jage-test-game.jage-test-game" not in r_floor_bad.stdout
            or "this job does not start" not in r_floor_bad.stdout
        ):
            failures.append(f"disk floor above the free space did not refuse and name the cache: rc={r_floor_bad.returncode} {r_floor_bad.stdout.strip()}")
        r_floor_ok = _run_cache_cli(script, ["--disk-floor", "--floor-gib", "0", "--darwin-cache-dir", str(d10)], root, env, failures)
        if r_floor_ok.returncode != 0 or "--disk-floor: ok" not in r_floor_ok.stdout:
            failures.append(f"disk floor of 0 did not pass: rc={r_floor_ok.returncode} {r_floor_ok.stdout.strip()}")

        if not sentinel_entry.exists() or not sentinel_done.exists():
            failures.append("sweep touched aged sentinel entry via JAGE_USER_CACHE_DIR outside isolated cache dirs")

    return failures


def main(argv: list[str]) -> int:
    script = pathlib.Path(argv[1]).resolve() if len(argv) > 1 else (SCRIPT_DIR / "check_test_caches.py")
    failures = run_cases(script)
    for line in failures:
        print(f"FAIL: {line}")
    if failures:
        return 1
    print("test_cache_headroom: ok (11 cases, isolated cache dirs verified)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
