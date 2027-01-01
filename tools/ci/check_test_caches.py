#!/usr/bin/env python3
"""Test cache guard, macOS bundle-id attribution check, bounded Metal/native cache sweep and CI check (manual 01, "User caches").

Modes:
  check_test_caches.py --check-scratch-home <repo-root>
  check_test_caches.py --check-binaries <build-dir> [--require-all]
  check_test_caches.py --sweep [--darwin-cache-dir <dir>] [--user-cache-dir <dir>] [--native-work-dir <dir>]
                               [--unvalidated-cap-mib <n>] [--unvalidated-warm-mib <n>]
                               [--validated-cap-mib <n>] [--validated-warm-mib <n>]
                               [--aggregate-cap-mib <n>] [--aggregate-headroom-mib <n>]
                               [--native-max-age-days <n>]
  check_test_caches.py --snapshot <out-json> [--darwin-cache-dir <dir>]
  check_test_caches.py --check <snapshot-json> [--darwin-cache-dir <dir>] [--job-root <dir>]...
                               [--unvalidated-cap-mib <n>] [--unvalidated-warm-mib <n>]
                               [--validated-cap-mib <n>] [--validated-warm-mib <n>]
                               [--aggregate-cap-mib <n>]
  check_test_caches.py --disk-floor [--runner-caches] [--floor-gib <n>] [--darwin-cache-dir <dir>]
  check_test_caches.py --self-test [scratch-dir]
"""
from __future__ import annotations

import argparse
import contextlib
import hashlib
import io
import json
import os
import pathlib
import plistlib
import re
import shutil
import stat
import subprocess
import sys
import time
import unittest.mock

try:
    import fcntl
except ImportError:  # Windows
    fcntl = None  # type: ignore[assignment]

SCAN_ROOTS = ("engine", "cli", "tests", "tools/ci", "tools/gates")
SKIP_REL = {
    "tools/ci/check_test_caches.py",
    "tools/ci/check_ci_coverage.py",
    "engine/platform/src/posix/file_posix.cpp",
    "engine/platform/src/win32/file_win32.cpp",
    "engine/scripting/src/code_build.cpp",
    "engine/scripting/src/toolchain.cpp",
    "engine/build/src/export_package.cpp",
    "engine/editor/src/ide.cpp",
    "engine/platform/tests/test_platform.cpp",
}
EXTENSIONS = (".cmake", ".py", ".sh", ".cpp", ".hpp", ".mm")

CACHE_ENV_RE = re.compile(r"""(?:XDG_CACHE_HOME|LOCALAPPDATA)\s*(?:=|,|"\s*,|'\s*:)""")
DATA_ENV_RE = re.compile(r"""(?:XDG_DATA_HOME|APPDATA|LOCALAPPDATA)\s*(?:=|,|"\s*,|'\s*:)""")
PY_HOME_RE = re.compile(r"""(?:\bHOME\s*=|["']HOME["']\s*[:\]])""")
CMAKE_ENV_HOME_RE = re.compile(r"""-E\s+env\b[^\n)]*\bHOME=""")
CMAKE_SET_HOME_RE = re.compile(r"""\bset\(\s*ENV\{HOME\}""")
CMAKE_PROP_HOME_RE = re.compile(r"""\bENVIRONMENT(?:_MODIFICATION)?\b[^\n)]*\b(?:HOME|XDG_CACHE_HOME|XDG_DATA_HOME|LOCALAPPDATA|APPDATA)=""")
SH_HOME_RE = re.compile(r"""(?:^|[;&|]\s*|export\s+|\benv\b[^\n;&|]*\s)HOME=""")
SH_CLEAR_ENV_RE = re.compile(r"""^(?:\S*/)?env\s+-i\s""")
CPP_HOME_SET_RE = re.compile(r"""(?:(?<!get_env)(?<!getenv)\(|\{)\s*"HOME"\s*,""")
CPP_CACHE_SET_RE = re.compile(r"""(?:(?<!get_env)(?<!getenv)\(|\{)\s*"(?:XDG_CACHE_HOME|LOCALAPPDATA)"\s*,""")
CPP_DATA_SET_RE = re.compile(r"""(?:(?<!get_env)(?<!getenv)\(|\{)\s*"(?:XDG_DATA_HOME|APPDATA|LOCALAPPDATA)"\s*,""")

TOOL_BUNDLE_ID = "io.jage.engine"
TEST_BUNDLE_PREFIX = "de.silentfuture.jage-test."
GAME_BUNDLE_PREFIX = "com.jage-test-game."
# The file the engine leaves in each gpuarchiver-* folder it takes: pid=, exe= and tmp= of its process (manual 08, "Metal's archiver folders").
OWNER_FILE_NAME = ".jage-owner"
LIVE_LOCK_NAME = ".jage-live"
# The engine's folder in the user's cache.
ENGINE_USER_FOLDER = "jage" if sys.platform.startswith("linux") else "JAGE"

METAL_CACHE_FOLDERS = ("com.apple.metal", "com.apple.metalfe", "com.apple.gpuarchiver")

# Unvalidated bounds from the warm-set rule, validated W the former 1280 MiB cap, aggregate headroom 1.5x a cold test run.
DEFAULT_UNVALIDATED_WARM_MIB = 256
DEFAULT_UNVALIDATED_CAP_MIB = 2 * DEFAULT_UNVALIDATED_WARM_MIB
DEFAULT_VALIDATED_WARM_MIB = 1280
DEFAULT_VALIDATED_CAP_MIB = 2 * DEFAULT_VALIDATED_WARM_MIB
DEFAULT_AGGREGATE_CAP_MIB = 5376
DEFAULT_AGGREGATE_HEADROOM_MIB = 2464
DEFAULT_NATIVE_MAX_AGE_DAYS = 30
DEFAULT_DISK_FLOOR_GIB = 40
RUNNER_STORE_CAP_BYTES = 2 * 1024 ** 3
RUNNER_MAX_AGE_DAYS = 7
METAL_ABI_RE = re.compile(r"[0-9]+(?:_[0-9]+)*(?:_ShaderValidation)?")

# Only observed overflow shard names are deleted individually; unknown files stay untouched unless a class primary resets.
OVERFLOW_SHARD_RE = re.compile(r"^(?:libraries|functions)[1-9][0-9]*\.(?:data|list)$")


def scan_text(rel: str, text: str) -> list[str]:
    findings: list[str] = []
    if rel in SKIP_REL:
        return findings

    if rel.endswith(".cmake") or pathlib.PurePosixPath(rel).name == "CMakeLists.txt":
        lines = text.splitlines()
        for idx, line in enumerate(lines, 1):
            stripped = line.lstrip()
            if stripped.startswith("#"):
                continue
            if CMAKE_ENV_HOME_RE.search(line):
                window = "\n".join(lines[max(0, idx - 1):min(len(lines), idx + 4)])
                if "JAGE_USER_CACHE_DIR" not in window:
                    findings.append(
                        f"{rel}:{idx}: cmake -E env sets scratch HOME without unsetting or repointing JAGE_USER_CACHE_DIR"
                    )
                if "JAGE_USER_DATA_DIR" not in window:
                    findings.append(
                        f"{rel}:{idx}: cmake -E env sets scratch HOME without unsetting or repointing JAGE_USER_DATA_DIR"
                    )
            elif CMAKE_SET_HOME_RE.search(line) and "_saved_home" not in line:
                window = "\n".join(lines[max(0, idx - 1):min(len(lines), idx + 7)])
                if "JAGE_USER_CACHE_DIR" not in window:
                    findings.append(
                        f"{rel}:{idx}: set(ENV{{HOME}}) sets scratch HOME without unsetting or repointing JAGE_USER_CACHE_DIR"
                    )
                if "JAGE_USER_DATA_DIR" not in window:
                    findings.append(
                        f"{rel}:{idx}: set(ENV{{HOME}}) sets scratch HOME without unsetting or repointing JAGE_USER_DATA_DIR"
                    )
            elif CMAKE_PROP_HOME_RE.search(line):
                window = "\n".join(lines[max(0, idx - 1):min(len(lines), idx + 4)])
                if "JAGE_USER_CACHE_DIR" not in window:
                    findings.append(
                        f"{rel}:{idx}: CTest ENVIRONMENT overrides HOME/cache env without unsetting or repointing JAGE_USER_CACHE_DIR"
                    )
                if "JAGE_USER_DATA_DIR" not in window:
                    findings.append(
                        f"{rel}:{idx}: CTest ENVIRONMENT overrides HOME/data env without unsetting or repointing JAGE_USER_DATA_DIR"
                    )
        return findings

    if rel.endswith(".sh"):
        in_test_sh = rel.startswith(("tools/ci/", "engine/", "tests/", "cli/"))
        if not in_test_sh:
            return findings
        lines = text.splitlines()
        for idx, line in enumerate(lines, 1):
            stripped = line.lstrip()
            if stripped.startswith("#"):
                continue
            if SH_CLEAR_ENV_RE.search(stripped):  # nothing is inherited, so there is nothing to unset
                continue
            if SH_HOME_RE.search(stripped) or CACHE_ENV_RE.search(stripped) or DATA_ENV_RE.search(stripped):
                window = "\n".join(lines[max(0, idx - 2):min(len(lines), idx + 4)])
                if (SH_HOME_RE.search(stripped) or CACHE_ENV_RE.search(stripped)) and "JAGE_USER_CACHE_DIR" not in window:
                    findings.append(
                        f"{rel}:{idx}: shell script overrides HOME/cache env without unsetting or repointing JAGE_USER_CACHE_DIR"
                    )
                if (SH_HOME_RE.search(stripped) or DATA_ENV_RE.search(stripped)) and "JAGE_USER_DATA_DIR" not in window:
                    findings.append(
                        f"{rel}:{idx}: shell script overrides HOME/data env without unsetting or repointing JAGE_USER_DATA_DIR"
                    )
        return findings

    if rel.endswith(".py"):
        cache_lines = []
        data_lines = []
        for idx, line in enumerate(text.splitlines(), 1):
            stripped = line.lstrip()
            if stripped.startswith("#"):
                continue
            is_home = bool(PY_HOME_RE.search(stripped))
            if is_home or CACHE_ENV_RE.search(stripped):
                cache_lines.append(idx)
            if is_home or DATA_ENV_RE.search(stripped):
                data_lines.append(idx)
        if cache_lines and "JAGE_USER_CACHE_DIR" not in text:
            findings.append(
                f"{rel}:{cache_lines[0]}: overrides HOME/XDG_CACHE_HOME/LOCALAPPDATA without unsetting or repointing JAGE_USER_CACHE_DIR"
            )
        if data_lines and "JAGE_USER_DATA_DIR" not in text:
            findings.append(
                f"{rel}:{data_lines[0]}: overrides HOME/XDG_DATA_HOME/APPDATA/LOCALAPPDATA without unsetting or repointing JAGE_USER_DATA_DIR"
            )
        return findings

    in_test_cpp = ("/tests/" in f"/{rel}" or rel.startswith(("tests/", "engine/test/"))
                   or pathlib.PurePosixPath(rel).name.startswith("test_"))
    if not in_test_cpp:
        return findings
    cache_lines = []
    data_lines = []
    for idx, line in enumerate(text.splitlines(), 1):
        stripped = line.lstrip()
        if stripped.startswith(("#", "//")):
            continue
        is_home = bool(CPP_HOME_SET_RE.search(stripped))
        if is_home or CPP_CACHE_SET_RE.search(stripped):
            cache_lines.append(idx)
        if is_home or CPP_DATA_SET_RE.search(stripped):
            data_lines.append(idx)
    if cache_lines and "JAGE_USER_CACHE_DIR" not in text:
        findings.append(
            f"{rel}:{cache_lines[0]}: overrides HOME/XDG_CACHE_HOME/LOCALAPPDATA without unsetting or repointing JAGE_USER_CACHE_DIR"
        )
    if data_lines and "JAGE_USER_DATA_DIR" not in text:
        findings.append(
            f"{rel}:{data_lines[0]}: overrides HOME/XDG_DATA_HOME/APPDATA/LOCALAPPDATA without unsetting or repointing JAGE_USER_DATA_DIR"
        )
    return findings


def check_scratch_home(repo_root: pathlib.Path) -> list[str]:
    findings: list[str] = []
    for sub in SCAN_ROOTS:
        base = repo_root / sub
        if not base.exists():
            continue
        for path in sorted(base.rglob("*")):
            if not path.is_file():
                continue
            if not (path.name.endswith(EXTENSIONS) or path.name == "CMakeLists.txt"):
                continue
            rel = path.relative_to(repo_root).as_posix()
            if rel.startswith("build/") or "/.git/" in f"/{rel}" or (
                "/build/" in f"/{rel}" and not rel.startswith("engine/build/")
            ):
                continue
            try:
                text = path.read_text(encoding="utf-8", errors="replace")
            except OSError:
                continue
            findings.extend(scan_text(rel, text))
    return findings


def parse_otool_plist(output: str) -> dict[str, object] | None:
    start = output.find("<?xml")
    if start < 0:
        return None
    data = plistlib.loads(output[start:].encode("utf-8"))
    if not isinstance(data, dict):
        return None
    return data


def read_embedded_plist(binary: pathlib.Path) -> dict[str, object] | None:
    proc = subprocess.run(
        ["otool", "-P", str(binary)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        return None
    return parse_otool_plist(proc.stdout)


def verify_binary_plist(kind: str, label: str, expected: str, plist: dict[str, object] | None) -> str | None:
    bid = plist.get("CFBundleIdentifier") if isinstance(plist, dict) else None
    if kind == "tool":
        if bid != TOOL_BUNDLE_ID:
            return f"{label}: expected CFBundleIdentifier={TOOL_BUNDLE_ID!r}, got {bid!r}"
        if isinstance(plist, dict) and "CFBundleName" in plist:
            return f"{label}: unexpected CFBundleName={plist['CFBundleName']!r} in embedded Info.plist"
        purpose = plist.get("NSMicrophoneUsageDescription") if plist else None
        if not isinstance(purpose, str) or not purpose.strip():
            return f"{label}: voice chat needs NSMicrophoneUsageDescription"
        return None
    if kind == "player":
        if isinstance(bid, str) and (bid.startswith(TEST_BUNDLE_PREFIX) or bid == TOOL_BUNDLE_ID):
            return f"{label}: shipped player runtime must not embed JAGE tool/test CFBundleIdentifier ({bid!r})"
        if bid is not None:
            return f"{label}: shipped player runtime carries unexpected embedded CFBundleIdentifier={bid!r}"
        return None
    if kind == "test":
        if bid != expected:
            return f"{label}: expected CFBundleIdentifier={expected!r}, got {bid!r}"
        return None
    return f"{label}: unknown binary kind {kind!r}"


def check_binaries(build_dir: pathlib.Path, require_all: bool = False) -> tuple[list[str], dict[str, int]]:
    findings: list[str] = []
    counts = {"tool": 0, "player": 0, "test": 0}
    if sys.platform != "darwin":
        return findings, counts

    entries: list[tuple[str, str, str, pathlib.Path]] = []
    manifest = build_dir / "generated" / "macos-plists" / "targets.txt"
    if manifest.is_file():
        for line in manifest.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if not line:
                continue
            parts = line.split("\t")
            if len(parts) != 4:
                findings.append(f"{manifest}: malformed target row: {line!r}")
                continue
            kind, target, expected, path_str = parts
            entries.append((kind, target, expected, pathlib.Path(path_str)))
    else:
        jage_bin = build_dir / "cli" / "jage"
        entries.append(("tool", "jage", TOOL_BUNDLE_ID, jage_bin))
        for rel_p in ("engine/player/jage-player", "engine/player/jage_player_drill", "player/runtime/jage-player"):
            entries.append(("player", rel_p, "NONE", build_dir / rel_p))

    seen_paths = {p.resolve() for _, _, _, p in entries if p.exists()}
    staged_player = build_dir / "player" / "runtime" / "jage-player"
    if staged_player.is_file() and staged_player.resolve() not in seen_paths:
        entries.append(("player", "player/runtime/jage-player", "NONE", staged_player))

    for kind, target, expected, binary in entries:
        if not binary.is_file():
            if require_all:
                findings.append(f"{target}: expected binary not built at {binary}")
            continue
        counts[kind] = counts.get(kind, 0) + 1
        if target == "jage_installed" and kind != "tool":
            findings.append(f"{target}: installed CLI must carry the tool identity and microphone purpose")
        err = verify_binary_plist(kind, f"{target} ({binary.name})", expected, read_embedded_plist(binary))
        if err:
            findings.append(err)

    total = sum(counts.values())
    if total == 0:
        findings.append(f"{build_dir}: no built macOS executables found to check")
    return findings, counts


def default_darwin_cache_dir() -> pathlib.Path | None:
    if sys.platform != "darwin":
        return None
    try:
        val = os.confstr("CS_DARWIN_USER_CACHE_DIR")
        if val:
            return pathlib.Path(val)
    except (AttributeError, ValueError, OSError):
        pass
    proc = subprocess.run(["getconf", "DARWIN_USER_CACHE_DIR"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, check=False)
    if proc.returncode == 0 and proc.stdout.strip():
        return pathlib.Path(proc.stdout.strip())
    return None


def default_user_cache_dir() -> pathlib.Path | None:
    override = os.environ.get("JAGE_USER_CACHE_DIR", "").strip()
    if override and pathlib.Path(override).is_absolute():
        return pathlib.Path(override)
    if sys.platform == "darwin":
        home = os.environ.get("HOME", "")
        return pathlib.Path(home) / "Library" / "Caches" if home else None
    if os.name == "nt":
        local = os.environ.get("LOCALAPPDATA", "")
        return pathlib.Path(local) if local else None
    xdg = os.environ.get("XDG_CACHE_HOME", "")
    if xdg:
        return pathlib.Path(xdg)
    home = os.environ.get("HOME", "")
    return pathlib.Path(home) / ".cache" if home else None


def default_native_work_dir() -> pathlib.Path:
    if os.name == "nt":
        base = os.environ.get("ProgramData") or os.environ.get("PROGRAMDATA") or r"C:\ProgramData"
        return native_work_dir_of_sid(pathlib.Path(base) / "jage-native", windows_user_sid())
    return own_native_work_dir(pathlib.Path("/tmp/jage-native"))


def windows_user_sid() -> str:
    """This user's SID (S-1-5-21-...); empty when whoami does not answer."""
    whoami = pathlib.Path(os.environ.get("SystemRoot") or r"C:\Windows") / "System32" / "whoami.exe"
    try:
        out = subprocess.run([str(whoami), "/user", "/fo", "csv", "/nh"], capture_output=True, text=True, errors="replace", timeout=60, check=False).stdout
    except (OSError, subprocess.TimeoutExpired):
        return ""
    found = re.search(r'"(S-1-[0-9-]+)"\s*$', out)
    return found.group(1) if found else ""


def native_work_dir_of_sid(shared: pathlib.Path, sid: str) -> pathlib.Path:
    """On Windows a user has a folder of their own beside the shared one only where the shared one is another's."""
    beside = shared.with_name(f"{shared.name}-{hashlib.sha256(sid.encode()).hexdigest()[:8]}")
    return beside if sid and beside.is_dir() else shared


def own_native_work_dir(shared: pathlib.Path) -> pathlib.Path:
    """The folder this user's compiles work in (jage::build::native_work_root): the shared one, or their own beside it when that is another's."""
    try:
        st = os.lstat(shared)
    except FileNotFoundError:
        return shared
    mine = stat.S_ISDIR(st.st_mode) and st.st_uid == os.geteuid()
    return shared if mine else shared.with_name(f"{shared.name}-{os.geteuid()}")


def try_lock_exclusive(lock_path: pathlib.Path, create: bool = True) -> int | None:
    if fcntl is None:
        return None
    flags = os.O_RDONLY
    if create:
        flags |= os.O_CREAT
    if hasattr(os, "O_CLOEXEC"):
        flags |= os.O_CLOEXEC
    try:
        fd = os.open(str(lock_path), flags, 0o644)
    except OSError:
        return None
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        os.close(fd)
        return None
    except OSError:
        os.close(fd)
        return None
    return fd


def release_lock(fd: int | None) -> None:
    if fd is not None and fd >= 0:
        try:
            os.close(fd)
        except OSError:
            pass


def lock_bundle(bundle_dir: pathlib.Path) -> list[int] | None:
    fd = try_lock_exclusive(bundle_dir / LIVE_LOCK_NAME, create=True)
    return None if fd is None else [fd]


def release_locks(fds: list[int] | None) -> None:
    for fd in fds or []:
        release_lock(fd)


def empty_bundle(bundle_dir: pathlib.Path) -> None:
    # Children only: the folder and its lock files stay, so no process can lock an unlinked inode.
    try:
        with os.scandir(bundle_dir) as it:
            children = [pathlib.Path(entry.path) for entry in it if entry.name != LIVE_LOCK_NAME]
    except OSError:
        children = []
    for child in children:
        if child.is_symlink() or not child.is_dir():
            try:
                child.unlink()
            except OSError:
                pass
        else:
            shutil.rmtree(child, ignore_errors=True)


def dir_size_and_mtime(path: pathlib.Path) -> tuple[int, float]:
    total = 0
    latest = 0.0
    try:
        st = path.lstat()
        latest = st.st_mtime
        if not path.is_dir() or path.is_symlink():
            return st.st_size, latest
    except OSError:
        return 0, 0.0
    stack = [path]
    while stack:
        cur = stack.pop()
        try:
            with os.scandir(cur) as it:
                for entry in it:
                    try:
                        st = entry.stat(follow_symlinks=False)
                        if st.st_mtime > latest:
                            latest = st.st_mtime
                        if entry.is_dir(follow_symlinks=False):
                            stack.append(pathlib.Path(entry.path))
                        else:
                            total += st.st_size
                    except OSError:
                        continue
        except OSError:
            continue
    return total, latest


def metal_class_dirs(bundle_dir: pathlib.Path) -> dict[str, list[pathlib.Path]]:
    classes: dict[str, list[pathlib.Path]] = {"unvalidated": [], "_ShaderValidation": []}
    metal_dir = bundle_dir / "com.apple.metal"
    if metal_dir.is_symlink() or not metal_dir.is_dir():
        return classes
    try:
        with os.scandir(metal_dir) as it:
            for entry in it:
                if not entry.is_dir(follow_symlinks=False):
                    continue
                if entry.name == "archiveUsage.db":
                    continue
                p = pathlib.Path(entry.path)
                if entry.name.endswith("_ShaderValidation"):
                    classes["_ShaderValidation"].append(p)
                else:
                    classes["unvalidated"].append(p)
    except OSError:
        pass
    classes["unvalidated"].sort()
    classes["_ShaderValidation"].sort()
    return classes


def list_gpuarchiver_dirs(bundle_dir: pathlib.Path) -> list[pathlib.Path]:
    ga_dir = bundle_dir / "com.apple.gpuarchiver"
    if ga_dir.is_symlink() or not ga_dir.is_dir():
        return []
    found: list[pathlib.Path] = []
    try:
        with os.scandir(ga_dir) as it:
            for entry in it:
                if entry.is_dir(follow_symlinks=False) and entry.name.startswith("gpuarchiver-"):
                    found.append(pathlib.Path(entry.path))
    except OSError:
        pass
    found.sort()
    return found


def gpuarchiver_made_since(bundle_dir: pathlib.Path, listed: object, taken_at: float) -> list[pathlib.Path]:
    # A folder the snapshot listed or that was made before it is another process's leftover, never the job's.
    names = set(listed) if isinstance(listed, list) else set()
    made: list[pathlib.Path] = []
    for ga in list_gpuarchiver_dirs(bundle_dir):
        if ga.name in names:
            continue
        try:
            st = ga.stat()
        except OSError:
            continue
        created = min(float(getattr(st, "st_birthtime", st.st_mtime)), float(st.st_mtime))
        # a file's time may come from a clock that steps every 16 ms, and then lies before the snapshot taken just before it
        if created + 0.02 < taken_at:
            continue
        made.append(ga)
    return made


def read_gpuarchiver_owner(folder: pathlib.Path) -> dict[str, str] | None:
    try:
        text = (folder / OWNER_FILE_NAME).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    fields: dict[str, str] = {}
    for line in text.splitlines():
        key, sep, value = line.partition("=")
        if sep and key.strip():
            fields[key.strip()] = value.strip()
    return fields or None


def path_within(path: str, root: pathlib.Path) -> bool:
    if not path:
        return False
    try:
        real_root = os.path.realpath(root)
        real_path = os.path.realpath(path)
        if os.path.commonpath([real_path, real_root]) == real_root:
            return True
    except ValueError:
        return False
    # realpath keeps the spelled case: ask the file system whether a parent is the root itself.
    for parent in (pathlib.Path(real_path), *pathlib.Path(real_path).parents):
        try:
            if os.path.samefile(parent, real_root):
                return True
        except OSError:
            continue
    return False


def made_outside_job(owner: dict[str, str] | None, job_roots: list[pathlib.Path] | None) -> bool:
    # Another process's only when both its absolute exe and tmp lie in none of the job's roots; an unknown maker is the job's.
    if owner is None or not job_roots:
        return False
    paths = [owner.get("exe", ""), owner.get("tmp", "")]
    if not all(os.path.isabs(p) for p in paths):
        return False
    return not any(path_within(p, r) for p in paths for r in job_roots)


def gpuarchiver_job_findings(
    label: str,
    bundle_dir: pathlib.Path,
    before_names: object,
    before_count: int,
    after_count: int,
    taken_at: float,
    job_roots: list[pathlib.Path] | None,
    growth_lines: list[str],
) -> list[str]:
    made = gpuarchiver_made_since(bundle_dir, before_names, taken_at)
    others: list[pathlib.Path] = []
    for ga in made:
        owner = read_gpuarchiver_owner(ga)
        if owner is not None and made_outside_job(owner, job_roots):
            others.append(ga)
            growth_lines.append(
                f"  other process, not counted: {label}: gpuarchiver folder {ga} was made by pid {owner.get('pid', '?')} of {owner.get('exe', '?')} "
                f"(temp {owner.get('tmp', '?')}), outside this job"
            )
    findings: list[str] = []
    counted = after_count - len(others)
    if counted > before_count:
        findings.append(f"{label}: gpuarchiver count increased from {before_count} to {counted} against snapshot")
    for ga in made:
        if ga not in others:
            findings.append(f"{label}: leftover gpuarchiver folder {ga}")
    return findings


def list_jage_bundle_dirs(darwin_cache_dir: pathlib.Path) -> tuple[pathlib.Path | None, list[pathlib.Path]]:
    tool_dir: pathlib.Path | None = None
    test_dirs: list[pathlib.Path] = []
    if not darwin_cache_dir.is_dir():
        return tool_dir, test_dirs
    try:
        with os.scandir(darwin_cache_dir) as it:
            for entry in it:
                if not entry.is_dir(follow_symlinks=False):
                    continue
                if entry.name == TOOL_BUNDLE_ID:
                    tool_dir = pathlib.Path(entry.path)
                elif entry.name.startswith(TEST_BUNDLE_PREFIX):
                    test_dirs.append(pathlib.Path(entry.path))
    except OSError:
        pass
    test_dirs.sort()
    return tool_dir, test_dirs


def list_game_dirs(darwin_cache_dir: pathlib.Path) -> list[pathlib.Path]:
    # A built game's bundle folder (the test game's com.jage-test-game.*, any game a test builds and starts): named so, or holding a live lock file.
    games: list[pathlib.Path] = []
    if not darwin_cache_dir.is_dir():
        return games
    try:
        with os.scandir(darwin_cache_dir) as it:
            for entry in it:
                if not entry.is_dir(follow_symlinks=False):
                    continue
                if entry.name == TOOL_BUNDLE_ID or entry.name.startswith(TEST_BUNDLE_PREFIX) or entry.name.startswith("com.apple."):
                    continue
                if entry.name.startswith(GAME_BUNDLE_PREFIX) or os.path.exists(os.path.join(entry.path, LIVE_LOCK_NAME)):
                    games.append(pathlib.Path(entry.path))
    except OSError:
        pass
    games.sort()
    return games


def sweep_gpuarchiver(bundle_dir: pathlib.Path) -> int:
    removed = 0
    for victim in list_gpuarchiver_dirs(bundle_dir):
        shutil.rmtree(victim, ignore_errors=True)
        if not victim.exists():
            removed += 1
    return removed


def sweep_native_cache(
    native_cache_dir: pathlib.Path,
    native_work_dir: pathlib.Path,
    max_age_days: float,
    now: float | None = None,
) -> dict[str, int]:
    stats = {"removed_entries": 0, "removed_locks": 0, "skipped_locked": 0, "kept_young": 0}
    if now is None:
        now = time.time()
    cutoff = now - max_age_days * 86400.0

    if native_cache_dir.is_dir():
        try:
            entries = sorted(native_cache_dir.iterdir())
        except OSError:
            entries = []
        for entry in entries:
            if entry.is_symlink() or not entry.is_dir():
                continue
            key = entry.name
            _, mtime = dir_size_and_mtime(entry)
            if mtime > cutoff:
                stats["kept_young"] += 1
                continue
            work_lock = native_work_dir / f"{key}.lock"
            sibling_lock = native_cache_dir / f"{key}.lock"
            work_fd: int | None = None
            sib_fd: int | None = None
            try:
                try:
                    native_work_dir.mkdir(parents=True, exist_ok=True)
                except OSError:
                    stats["skipped_locked"] += 1
                    continue
                work_fd = try_lock_exclusive(work_lock, create=True)
                if work_fd is None:
                    stats["skipped_locked"] += 1
                    continue
                if sibling_lock.exists():
                    sib_fd = try_lock_exclusive(sibling_lock, create=False)
                    if sib_fd is None:
                        stats["skipped_locked"] += 1
                        continue
                shutil.rmtree(entry, ignore_errors=True)
                if not entry.exists():
                    stats["removed_entries"] += 1
                work_dir = native_work_dir / key
                if work_dir.is_dir() and not work_dir.is_symlink():
                    shutil.rmtree(work_dir, ignore_errors=True)
                if work_fd is not None and work_lock.is_file():
                    try:
                        work_lock.unlink()
                        stats["removed_locks"] += 1
                    except OSError:
                        pass
                if sib_fd is not None and sibling_lock.is_file():
                    try:
                        sibling_lock.unlink()
                        stats["removed_locks"] += 1
                    except OSError:
                        pass
            finally:
                release_lock(sib_fd)
                release_lock(work_fd)

    # Sweep orphaned aged lock files whose cache entry is already gone.
    for lock_root in (native_work_dir, native_cache_dir):
        if not lock_root.is_dir():
            continue
        try:
            lock_files = sorted(lock_root.glob("*.lock"))
        except OSError:
            lock_files = []
        for lf in lock_files:
            if not lf.is_file():
                continue
            key = lf.name[:-5]
            if (native_cache_dir / key).exists():
                continue
            try:
                if lf.stat().st_mtime > cutoff:
                    continue
            except OSError:
                continue
            fd = try_lock_exclusive(lf, create=False)
            if fd is None:
                stats["skipped_locked"] += 1
                continue
            try:
                if lock_root == native_work_dir:
                    work_dir = native_work_dir / key
                    if work_dir.is_dir() and not work_dir.is_symlink():
                        shutil.rmtree(work_dir, ignore_errors=True)
                lf.unlink()
                stats["removed_locks"] += 1
            except OSError:
                pass
            finally:
                release_lock(fd)

    return stats


def evict_overflow_shards(dirs: list[pathlib.Path]) -> int:
    removed = 0
    for d in dirs:
        try:
            with os.scandir(d) as it:
                for entry in it:
                    if entry.is_file(follow_symlinks=False) and OVERFLOW_SHARD_RE.match(entry.name):
                        try:
                            os.unlink(entry.path)
                            removed += 1
                        except OSError:
                            pass
        except OSError:
            continue
    return removed


def trim_metal_class(dirs: list[pathlib.Path], limit_bytes: int) -> int:
    # Same order as the pre-job sweep: overflow shards first, the whole class only when that is not enough.
    evict_overflow_shards(dirs)
    if sum(dir_size_and_mtime(d)[0] for d in dirs) > limit_bytes:
        for d in dirs:
            shutil.rmtree(d, ignore_errors=True)
    return sum(dir_size_and_mtime(d)[0] for d in dirs if d.exists())


def report_freed(root: pathlib.Path, group: str, removed: str, freed: int) -> None:
    print(f"runner caches: {group}: {removed} removed, {freed / 1024 ** 2:.1f} MiB freed, {shutil.disk_usage(root).free / 1024 ** 3:.1f} GiB free on the disk afterwards")


def open_files(root: pathlib.Path) -> dict[int, list[str]] | None:
    """The files under root that each living process of this account holds open; None when lsof does not say."""
    try:
        done = subprocess.run(["/usr/sbin/lsof", "-w", "-n", "-P", "-u", str(os.getuid()), "-Fpn"], capture_output=True, text=True, errors="replace", timeout=60)
    except (OSError, subprocess.SubprocessError):
        return None
    inside = "n" + os.path.realpath(root) + os.sep
    files: dict[int, list[str]] = {}
    named: set[int] = set()
    pid = 0
    for line in done.stdout.splitlines():
        if line.startswith("p"):
            pid = int(line[1:])
            files[pid] = []
        elif line.startswith("n"):
            named.add(pid)
            if line.startswith(inside):
                files[pid].append(line[1:])
    # A list without this process, or with a process whose files it cannot name, is not to be relied on.
    return {p: names for p, names in files.items() if names} if os.getpid() in files and named == set(files) else None


def process_starts(pids: list[int]) -> list[float]:
    """A time no later than the start of each process; 0 for one that ps does not name."""
    if not pids:
        return []
    now = time.time()
    try:
        done = subprocess.run(["/bin/ps", "-o", "pid=,etime=", "-p", ",".join(map(str, pids))], capture_output=True, text=True, errors="replace", timeout=60)
    except (OSError, subprocess.SubprocessError):
        return [0.0] * len(pids)
    starts: dict[int, float] = {}
    for m in re.finditer(r"^\s*(\d+)\s+(?:(\d+)-)?(?:(\d+):)?(\d+):(\d+)\s*$", done.stdout, re.M):
        pid, days, hours, minutes, seconds = (int(g or 0) for g in m.groups())
        starts[pid] = now - (days * 86400 + hours * 3600 + minutes * 60 + seconds + 1)
    return [starts.get(pid, 0.0) for pid in pids]


def without_living_maker(root: pathlib.Path, folders: list[pathlib.Path]) -> list[pathlib.Path]:
    """The archive folders that no living process holds open or can have made; none when that cannot be read."""
    held = open_files(root) if folders else {}
    if held is None:
        return []
    # A maker keeps no file of its archive folder open, but the shared store from its first compile to its end.
    shared = tuple(os.path.join(os.path.realpath(root), name, "") for name in ("com.apple.metal", "com.apple.gpuarchiver"))
    users = {pid: names for pid, names in held.items() if any(name.startswith(shared) for name in names)}
    oldest = min(process_starts(list(users)), default=float("inf"))
    names = [name for listed in users.values() for name in listed]
    return [d for d in folders if dir_size_and_mtime(d)[1] < oldest and not any(name.startswith(os.path.join(os.path.realpath(d), "")) for name in names)]


def sweep_runner_caches(root: pathlib.Path, now: float) -> None:
    cutoff = now - RUNNER_MAX_AGE_DAYS * 86400
    aged = [d for d in list_gpuarchiver_dirs(root) if 0 < dir_size_and_mtime(d)[1] < cutoff]
    stale = without_living_maker(root, aged)
    if len(stale) < len(aged):
        print(f"runner caches: com.apple.gpuarchiver: {len(aged) - len(stale)} older archive folders kept, a living process may have made them")
    held = sum(dir_size_and_mtime(d)[0] for d in stale)
    for folder in stale:
        shutil.rmtree(folder, ignore_errors=True)
    left = [d for d in stale if d.exists()]
    report_freed(root, "com.apple.gpuarchiver", f"{len(stale) - len(left)} archive folders older than {RUNNER_MAX_AGE_DAYS} days", held - sum(dir_size_and_mtime(d)[0] for d in left))

    # Only the id this tree writes: other projects' runs use com.apple.metal and the tool's former ids between two starts, when no lock tells.
    tool = root / TOOL_BUNDLE_ID
    if tool.is_symlink() or not tool.is_dir():
        return
    fds = lock_bundle(tool)
    if fds is None:
        print(f"runner caches: {tool} is in use, kept")
        return
    try:
        # The store keeps its primary files or loses the whole ABI folder: no primary goes by its own age.
        dirs = [d for group in metal_class_dirs(tool).values() for d in group if METAL_ABI_RE.fullmatch(d.name)]
        before = {d: dir_size_and_mtime(d) for d in dirs}
        held = sum(size for size, _ in before.values())
        shards = 0
        if held > RUNNER_STORE_CAP_BYTES:
            shards = evict_overflow_shards(dirs)
            # Taking a file out makes its folder look used just now, to this run and to the next job's.
            for folder, (_, used) in before.items():
                with contextlib.suppress(OSError):
                    os.utime(folder, (used, used))
        records = sorted((before[d][1], d, dir_size_and_mtime(d)[0]) for d in dirs)
        total = sum(size for _, _, size in records)
        for used, folder, size in records:
            if used >= cutoff and total <= RUNNER_STORE_CAP_BYTES:
                break
            shutil.rmtree(folder, ignore_errors=True)
            total -= 0 if folder.exists() else size
            print(f"runner caches: {folder} {'could not be removed' if folder.exists() else 'removed'}, {size / 1024 ** 2:.1f} MiB")
        left = [d for d in dirs if d.exists()]
        report_freed(root, TOOL_BUNDLE_ID, f"{shards} overflow files and {len(dirs) - len(left)} folders", held - sum(dir_size_and_mtime(d)[0] for d in left))
    finally:
        release_locks(fds)


def sweep_caches(
    darwin_cache_dir: pathlib.Path | None,
    user_cache_dir: pathlib.Path | None,
    native_work_dir: pathlib.Path | None,
    unvalidated_cap_bytes: int,
    validated_cap_bytes: int,
    aggregate_cap_bytes: int,
    native_max_age_days: float,
    now: float | None = None,
    unvalidated_warm_bytes: int = 0,
    validated_warm_bytes: int = 0,
    aggregate_headroom_bytes: int = 0,
) -> dict[str, object]:
    warnings: list[str] = []
    ga_removed = 0
    overflow_removed = 0
    classes_reset = 0
    aggregate_evicted = 0
    locked_skipped = 0
    game_folders = 0

    if darwin_cache_dir is not None and darwin_cache_dir.is_dir():
        tool_dir, test_dirs = list_jage_bundle_dirs(darwin_cache_dir)

        # Tool/editor folder (io.jage.engine): sweep gpuarchiver-* only while no jage is live, whose archive may still own one; only --runner-caches caps its Metal.
        if tool_dir is not None and list_gpuarchiver_dirs(tool_dir):
            fds = lock_bundle(tool_dir)
            if fds is None:
                locked_skipped += 1
            else:
                try:
                    ga_removed += sweep_gpuarchiver(tool_dir)
                finally:
                    release_locks(fds)

        # Per-executable Metal test cache sweep (every de.silentfuture.jage-test.*).
        class_caps = {
            "unvalidated": unvalidated_cap_bytes,
            "_ShaderValidation": validated_cap_bytes,
        }
        class_warm = {
            "unvalidated": max(0, unvalidated_warm_bytes),
            "_ShaderValidation": max(0, validated_warm_bytes),
        }
        folder_records: list[tuple[pathlib.Path, int, float, bool]] = []
        for tdir in test_dirs:
            last_use = dir_size_and_mtime(tdir)[1]
            fds = lock_bundle(tdir)
            if fds is None:
                locked_skipped += 1
                folder_records.append((tdir, dir_size_and_mtime(tdir)[0], last_use, True))
                continue
            try:
                ga_removed += sweep_gpuarchiver(tdir)
                classes = metal_class_dirs(tdir)
                for cname, dirs in classes.items():
                    if not dirs:
                        continue
                    cap = class_caps[cname]
                    sweep_limit = max(0, cap - class_warm[cname])
                    total = sum(dir_size_and_mtime(d)[0] for d in dirs)
                    if total <= sweep_limit:
                        continue
                    # Evict known overflow shards first; never delete unknown files individually.
                    overflow_removed += evict_overflow_shards(dirs)
                    after = sum(dir_size_and_mtime(d)[0] for d in dirs)
                    if after > sweep_limit:
                        if after > cap:
                            remaining_mib = after / (1024.0 * 1024.0)
                            cap_mib = cap / (1024.0 * 1024.0)
                            warnings.append(
                                f"WARNING: Metal cache class after overflow eviction exceeds cap for {tdir.name} "
                                f"(class={cname}, remaining={remaining_mib:.2f} MiB [{after} B], cap={cap_mib:.2f} MiB); "
                                f"resetting class and raising the cap with a new measurement is required"
                            )
                        for d in dirs:
                            shutil.rmtree(d, ignore_errors=True)
                        classes_reset += 1
                folder_records.append((tdir, dir_size_and_mtime(tdir)[0], last_use, False))
            finally:
                release_locks(fds)

        # Built games (the test game's com.jage-test-game.*, games a test builds and starts) have no warm budget: they count into the aggregate and go oldest first.
        game_dirs = list_game_dirs(darwin_cache_dir)
        game_folders = len(game_dirs)
        for gdir in game_dirs:
            last_use = dir_size_and_mtime(gdir)[1]
            fds = lock_bundle(gdir)
            if fds is None:
                locked_skipped += 1
                folder_records.append((gdir, dir_size_and_mtime(gdir)[0], last_use, True))
                continue
            try:
                ga_removed += sweep_gpuarchiver(gdir)
                folder_records.append((gdir, dir_size_and_mtime(gdir)[0], last_use, False))
            finally:
                release_locks(fds)

        # Aggregate cap across every test-executable and built-game folder: evict oldest unlocked folder first, never a locked one, children only under LOCK_EX.
        aggregate_bytes = sum(rec[1] for rec in folder_records)
        agg_sweep_limit = max(0, aggregate_cap_bytes - max(0, aggregate_headroom_bytes))
        if aggregate_bytes > agg_sweep_limit:
            unlocked = [rec for rec in folder_records if not rec[3] and rec[1] > 0]
            unlocked.sort(key=lambda r: (r[2], r[0].name))
            for tdir, sz, _, _ in unlocked:
                if aggregate_bytes <= agg_sweep_limit:
                    break
                fds = lock_bundle(tdir)
                if fds is None:
                    locked_skipped += 1
                    continue
                try:
                    empty_bundle(tdir)
                    after_sz, _ = dir_size_and_mtime(tdir)
                finally:
                    release_locks(fds)
                aggregate_bytes = max(0, aggregate_bytes - max(0, sz - after_sz))
                aggregate_evicted += 1

    native_stats = {"removed_entries": 0, "removed_locks": 0, "skipped_locked": 0, "kept_young": 0}
    if user_cache_dir is not None:
        work_dir = native_work_dir if native_work_dir is not None else default_native_work_dir()
        natives = [user_cache_dir / ENGINE_USER_FOLDER / sub for sub in (("native", "cache/native") if os.name == "nt" else ("native",))]
        for native_dir in [d for d in natives if d.exists()] or natives[:1]:
            for key, count in sweep_native_cache(native_dir, work_dir, native_max_age_days, now=now).items():
                native_stats[key] += count

    return {
        "warnings": warnings,
        "gpuarchiver_removed": ga_removed,
        "overflow_removed": overflow_removed,
        "classes_reset": classes_reset,
        "aggregate_evicted": aggregate_evicted,
        "locked_skipped": locked_skipped,
        "game_folders": game_folders,
        "native": native_stats,
    }


def take_snapshot(darwin_cache_dir: pathlib.Path | None) -> dict[str, object]:
    snap: dict[str, object] = {
        "darwin_cache_dir": str(darwin_cache_dir) if darwin_cache_dir is not None else "",
        "taken_at": time.time(),
        "tool": {"present": False, "gpuarchiver_count": 0, "gpuarchiver_names": [], "metal_bytes": 0},
        "tests": {},
    }
    if darwin_cache_dir is None or not darwin_cache_dir.is_dir():
        return snap

    tool_dir, test_dirs = list_jage_bundle_dirs(darwin_cache_dir)
    if tool_dir is not None:
        snap["tool"] = {
            "present": True,
            "gpuarchiver_count": len(list_gpuarchiver_dirs(tool_dir)),
            "gpuarchiver_names": [ga.name for ga in list_gpuarchiver_dirs(tool_dir)],
            "metal_bytes": dir_size_and_mtime(tool_dir / "com.apple.metal")[0] if (tool_dir / "com.apple.metal").is_dir() else 0,
        }
    tests_map: dict[str, object] = {}
    for tdir in test_dirs:
        classes = metal_class_dirs(tdir)
        tests_map[tdir.name] = {
            "total_bytes": dir_size_and_mtime(tdir)[0],
            "unvalidated_bytes": sum(dir_size_and_mtime(d)[0] for d in classes["unvalidated"]),
            "validated_bytes": sum(dir_size_and_mtime(d)[0] for d in classes["_ShaderValidation"]),
            "gpuarchiver_count": len(list_gpuarchiver_dirs(tdir)),
            "gpuarchiver_names": [ga.name for ga in list_gpuarchiver_dirs(tdir)],
        }
    snap["tests"] = tests_map
    return snap


def check_against_snapshot(
    snapshot_path: pathlib.Path,
    darwin_cache_dir: pathlib.Path | None,
    unvalidated_cap_bytes: int,
    validated_cap_bytes: int,
    aggregate_cap_bytes: int,
    unvalidated_warm_bytes: int | None = None,
    validated_warm_bytes: int | None = None,
    trim: bool = False,
    job_roots: list[pathlib.Path] | None = None,
) -> tuple[list[str], dict[str, object]]:
    before = json.loads(snapshot_path.read_text(encoding="utf-8"))
    after = take_snapshot(darwin_cache_dir)
    findings: list[str] = []
    growth_lines: list[str] = []
    trim_warnings: list[str] = []

    if darwin_cache_dir is None or not darwin_cache_dir.is_dir():
        return findings, {"after": after, "before": before, "growth_lines": growth_lines, "aggregate_bytes": 0, "warnings": trim_warnings}

    tool_dir, test_dirs = list_jage_bundle_dirs(darwin_cache_dir)
    live_skipped: set[str] = set()

    def try_lock_for_check(bdir: pathlib.Path) -> tuple[bool, list[int] | None]:
        if fcntl is None:
            return False, None
        live_file = bdir / LIVE_LOCK_NAME
        if not live_file.exists():
            return False, []
        fd = try_lock_exclusive(live_file, create=False)
        return (True, None) if fd is None else (False, [fd])

    before_tool = before.get("tool", {}) if isinstance(before.get("tool"), dict) else {}
    after_tool = after.get("tool", {}) if isinstance(after.get("tool"), dict) else {}
    b_tool_bytes = int(before_tool.get("metal_bytes", 0))
    a_tool_bytes = int(after_tool.get("metal_bytes", 0))
    b_tool_ga = int(before_tool.get("gpuarchiver_count", 0))
    taken_at = float(before.get("taken_at", 0.0))
    a_tool_ga = int(after_tool.get("gpuarchiver_count", 0))

    if tool_dir is not None:
        is_live, tool_fd = try_lock_for_check(tool_dir)
        if is_live:
            live_skipped.add(TOOL_BUNDLE_ID)
            growth_lines.append(f"  live, skipped {TOOL_BUNDLE_ID}")
        else:
            try:
                if not before_tool.get("present") and after_tool.get("present"):
                    growth_lines.append(f"  new  {TOOL_BUNDLE_ID}: metal=0->{a_tool_bytes} B (+{a_tool_bytes} B)")
                elif a_tool_bytes != b_tool_bytes:
                    dt = a_tool_bytes - b_tool_bytes
                    growth_lines.append(f"  grow {TOOL_BUNDLE_ID}: metal={b_tool_bytes}->{a_tool_bytes} B ({dt:+d} B)")
                findings.extend(
                    gpuarchiver_job_findings(TOOL_BUNDLE_ID, tool_dir, before_tool.get("gpuarchiver_names"), b_tool_ga, a_tool_ga, taken_at, job_roots, growth_lines)
                )
            finally:
                release_locks(tool_fd)

    before_tests = before.get("tests", {}) if isinstance(before.get("tests"), dict) else {}
    after_tests = after.get("tests", {}) if isinstance(after.get("tests"), dict) else {}
    test_dir_by_name = {td.name: td for td in test_dirs}
    aggregate_bytes = 0

    for name in sorted(set(before_tests.keys()) | set(after_tests.keys())):
        b_ent = before_tests.get(name) if isinstance(before_tests.get(name), dict) else None
        a_ent = after_tests.get(name) if isinstance(after_tests.get(name), dict) else None
        tdir = test_dir_by_name.get(name)
        if a_ent is None or tdir is None:
            continue
        is_live, tfd = try_lock_for_check(tdir)
        if is_live:
            live_skipped.add(name)
            growth_lines.append(f"  live, skipped {name}")
            continue
        try:
            a_unval = int(a_ent.get("unvalidated_bytes", 0))
            a_val = int(a_ent.get("validated_bytes", 0))
            a_ga = int(a_ent.get("gpuarchiver_count", 0))
            if b_ent is None:
                growth_lines.append(
                    f"  new  {name}: unvalidated=0->{a_unval} B (+{a_unval} B), _ShaderValidation=0->{a_val} B (+{a_val} B)"
                )
                b_ga = 0
            else:
                b_unval = int(b_ent.get("unvalidated_bytes", 0))
                b_val = int(b_ent.get("validated_bytes", 0))
                b_ga = int(b_ent.get("gpuarchiver_count", 0))
                du = a_unval - b_unval
                dv = a_val - b_val
                if du != 0 or dv != 0:
                    growth_lines.append(
                        f"  grow {name}: unvalidated={b_unval}->{a_unval} B ({du:+d} B), _ShaderValidation={b_val}->{a_val} B ({dv:+d} B)"
                    )
            b_names = b_ent.get("gpuarchiver_names") if b_ent is not None else None
            findings.extend(gpuarchiver_job_findings(name, tdir, b_names, b_ga, a_ga, taken_at, job_roots, growth_lines))
            b_unval = int(b_ent.get("unvalidated_bytes", 0)) if b_ent is not None else 0
            b_val = int(b_ent.get("validated_bytes", 0)) if b_ent is not None else 0
            classes = metal_class_dirs(tdir)
            unval_bytes = sum(dir_size_and_mtime(d)[0] for d in classes["unvalidated"])
            val_bytes = sum(dir_size_and_mtime(d)[0] for d in classes["_ShaderValidation"])
            for label, cname, size, base, cap, warm in (
                ("unvalidated", "unvalidated", unval_bytes, b_unval, unvalidated_cap_bytes, unvalidated_warm_bytes),
                ("_ShaderValidation", "_ShaderValidation", val_bytes, b_val, validated_cap_bytes, validated_warm_bytes),
            ):
                over_cap = size > cap
                over_growth = warm is not None and warm > 0 and (size - base) > warm
                if not (over_cap or over_growth):
                    continue
                if trim:
                    limit = max(0, cap - warm) if warm else cap
                    left = trim_metal_class(classes[cname], limit)
                    if left > cap:
                        findings.append(
                            f"{tdir.name}: {label} Metal cache {size / (1024 * 1024):.2f} MiB exceeds cap "
                            f"{cap / (1024 * 1024):.2f} MiB and the trim left {left / (1024 * 1024):.2f} MiB"
                        )
                    else:
                        trim_warnings.append(
                            f"WARNING: {tdir.name}: {label} Metal cache {size / (1024 * 1024):.2f} MiB over its run budget "
                            f"(cap {cap / (1024 * 1024):.2f} MiB), trimmed {size - left} B"
                        )
                    continue
                if over_cap:
                    findings.append(
                        f"{tdir.name}: {label} Metal cache {size / (1024 * 1024):.2f} MiB exceeds cap "
                        f"{cap / (1024 * 1024):.2f} MiB"
                    )
                if over_growth:
                    findings.append(
                        f"{tdir.name}: {label} Metal cache single-run growth {(size - base) / (1024 * 1024):.2f} MiB "
                        f"exceeds warm budget {warm / (1024 * 1024):.2f} MiB"  # type: ignore[operator]
                    )
            aggregate_bytes += dir_size_and_mtime(tdir)[0]
        finally:
            release_locks(tfd)

    game_bytes = 0
    for gdir in list_game_dirs(darwin_cache_dir):
        is_live, gfd = try_lock_for_check(gdir)
        if is_live:
            live_skipped.add(gdir.name)
            growth_lines.append(f"  live, skipped {gdir.name}")
            continue
        try:
            game_bytes += dir_size_and_mtime(gdir)[0]
        finally:
            release_locks(gfd)
    aggregate_bytes += game_bytes

    if aggregate_bytes > aggregate_cap_bytes:
        findings.append(
            f"aggregate {TEST_BUNDLE_PREFIX}* Metal cache {aggregate_bytes / (1024 * 1024):.2f} MiB exceeds cap "
            f"{aggregate_cap_bytes / (1024 * 1024):.2f} MiB (built games {game_bytes / (1024 * 1024):.2f} MiB of it)"
        )

    return findings, {
        "before": before,
        "after": after,
        "aggregate_bytes": aggregate_bytes,
        "growth_lines": growth_lines,
        "live_skipped": sorted(live_skipped),
        "warnings": trim_warnings,
    }


def metal_cache_bytes(entry: pathlib.Path) -> int:
    if entry.name in METAL_CACHE_FOLDERS:
        return dir_size_and_mtime(entry)[0]
    total = 0
    for name in METAL_CACHE_FOLDERS:
        sub = entry / name
        if sub.is_dir() and not sub.is_symlink():
            total += dir_size_and_mtime(sub)[0]
    return total


def check_disk_floor(
    darwin_cache_dir: pathlib.Path | None,
    floor_bytes: int,
    free_bytes: int | None = None,
    listed: int = 6,
) -> tuple[list[str], dict[str, object]]:
    gib = 1024.0 ** 3
    probe = darwin_cache_dir if darwin_cache_dir is not None and darwin_cache_dir.is_dir() else pathlib.Path(os.path.abspath(os.sep))
    free = free_bytes if free_bytes is not None else shutil.disk_usage(probe).free
    info: dict[str, object] = {"free_bytes": free, "floor_bytes": floor_bytes, "probe": str(probe)}
    if free >= floor_bytes:
        return [], info
    lines = [
        f"disk floor: {free / gib:.1f} GiB free on the volume of {probe}, below the floor of {floor_bytes / gib:.0f} GiB; this job does not start"
    ]
    rows: list[tuple[int, str]] = []
    if darwin_cache_dir is not None and darwin_cache_dir.is_dir():
        try:
            with os.scandir(darwin_cache_dir) as it:
                for entry in it:
                    if not entry.is_dir(follow_symlinks=False):
                        continue
                    size = metal_cache_bytes(pathlib.Path(entry.path))
                    if size > 0:
                        rows.append((size, entry.name))
        except OSError:
            pass
    rows.sort(key=lambda r: (-r[0], r[1]))
    total = sum(size for size, _ in rows)
    info["metal_bytes"] = total
    info["largest"] = [name for _, name in rows[:listed]]
    if rows:
        top = ", ".join(f"{name} {size / gib:.1f} GiB" for size, name in rows[:listed])
        lines.append(f"Metal caches under {darwin_cache_dir}: {total / gib:.1f} GiB in {len(rows)} folders, the largest {top}")
        lines.append(
            f"all of it is derived and rebuilt on the next start; --sweep bounds {TEST_BUNDLE_PREFIX}* and the built games, "
            f"--runner-caches bounds {TOOL_BUNDLE_ID} and com.apple.gpuarchiver; any other folder belongs to whoever runs that program: ask before it goes"
        )
    else:
        lines.append(f"no Metal cache under {darwin_cache_dir}: the space went elsewhere (the job folders under the runner's work folder, the compiler cache)")
    return lines, info


def _write_sized(path: pathlib.Path, size: int, mtime: float | None = None) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"x" * size)
    if mtime is not None:
        os.utime(path, (mtime, mtime))


def _run_tree_check(root: pathlib.Path, bad_py: str, good_py: str, bad_cm: str, good_cm: str) -> None:
    (root / "engine/player/tests").mkdir(parents=True, exist_ok=True)
    (root / "engine/build/tests").mkdir(parents=True, exist_ok=True)
    (root / "engine/player/tests/bad.py").write_text(bad_py, encoding="utf-8")
    (root / "engine/player/tests/CMakeLists.txt").write_text(bad_cm, encoding="utf-8")
    (root / "engine/build/tests/bad.cmake").write_text(
        'execute_process(COMMAND ${CMAKE_COMMAND} -E env "HOME=${_home}" "${_exe}")\n',
        encoding="utf-8",
    )
    assert len(check_scratch_home(root)) == 6
    (root / "engine/player/tests/bad.py").write_text(good_py, encoding="utf-8")
    (root / "engine/player/tests/CMakeLists.txt").write_text(good_cm, encoding="utf-8")
    (root / "engine/build/tests/bad.cmake").write_text(
        'execute_process(COMMAND ${CMAKE_COMMAND} -E env "JAGE_USER_CACHE_DIR=${_home}/cache" "JAGE_USER_DATA_DIR=${_home}/data" "HOME=${_home}" "${_exe}")\n',
        encoding="utf-8",
    )
    assert len(check_scratch_home(root)) == 0


def _set_tree_mtime(path: pathlib.Path, mtime: float) -> None:
    if path.is_dir() and not path.is_symlink():
        for root_dir, dirs, files in os.walk(path, topdown=False):
            for name in files:
                p = pathlib.Path(root_dir) / name
                if not p.is_symlink():
                    os.utime(p, (mtime, mtime))
            for name in dirs:
                p = pathlib.Path(root_dir) / name
                if not p.is_symlink():
                    os.utime(p, (mtime, mtime))
    if path.exists() and not path.is_symlink():
        os.utime(path, (mtime, mtime))


def _test_runner_caches(root: pathlib.Path) -> None:
    now = time.time()
    old, recent = now - (RUNNER_MAX_AGE_DAYS + 1) * 86400, now - 3600
    tool, archives = root / TOOL_BUNDLE_ID, root / "com.apple.gpuarchiver"
    metal = tool / "com.apple.metal"
    abi, functions = metal / "32024", metal / "16777235_355"

    def store(folder: pathlib.Path, names: tuple[str, ...], used: float, size: int = 100) -> None:
        for name in names:
            for suffix in ("data", "list"):
                _write_sized(folder / f"{name}.{suffix}", size, used)
        os.utime(folder, (used, used))

    def files(folder: pathlib.Path) -> list[str]:
        return sorted(p.relative_to(folder).as_posix() for p in folder.rglob("*") if p.is_file() and p.name != LIVE_LOCK_NAME)

    mac = sys.platform == "darwin"

    def sweep(*extra: str, **replaced: object) -> str:
        out = io.StringIO()
        if not mac:
            replaced.setdefault("open_files", lambda root: {})
        with unittest.mock.patch.dict(globals(), RUNNER_STORE_CAP_BYTES=1000, **replaced), contextlib.redirect_stdout(out):
            assert main(["check_test_caches.py", "--disk-floor", "--floor-gib", "0", "--darwin-cache-dir", str(root), *extra]) == 0
        return out.getvalue()

    store(abi, ("libraries",), old)
    store(abi, ("libraries1",), recent)
    store(metal / "16777235_354", ("functions", "functions1"), old)
    for name, used in (("gpuarchiver-old", old), ("gpuarchiver-new", recent), ("unrelated", old)):
        _write_sized(archives / name / "x", 3 * 1024 ** 2, used)
        os.utime(archives / name, (old, old))
    # Another project's runs on this account use these two between their starts, with no lock held: over the cap, old, and kept whole.
    others = [root, root / "org.example.tool"]
    for other in others:
        store(other / "com.apple.metal" / "32024", ("libraries", "libraries1", "libraries2"), old, 500)
    foreign = root / "elsewhere"
    store(foreign, ("libraries",), old)
    (metal / "32023").symlink_to(foreign, target_is_directory=True)
    (archives / "gpuarchiver-link").symlink_to(foreign, target_is_directory=True)
    before = files(root)
    sweep()
    assert files(root) == before, "a plain --disk-floor only measures"

    # Bug: the scratch of a process that lives longer than a week went, and Metal then refused to store that process's archive.
    shared_store = os.path.join(os.path.realpath(root), "com.apple.metal", "32024", "libraries.data")
    kept = "runner caches: com.apple.gpuarchiver: 1 older archive folders kept, a living process may have made them"
    for replaced in ({"open_files": lambda root: {4711: [shared_store]}, "process_starts": lambda pids: [old - 60]}, {"open_files": lambda root: None}):
        assert kept in sweep("--runner-caches", **replaced) and (archives / "gpuarchiver-old").is_dir(), replaced
    if mac:
        with (archives / "gpuarchiver-old" / "x").open("rb"):
            assert kept in sweep("--runner-caches") and (archives / "gpuarchiver-old").is_dir(), "a file of it is open"
        assert 0 < process_starts([1])[0] < process_starts([os.getpid()])[0] <= time.time() and process_starts([2 ** 30]) == [0.0]
    store(metal / "16777235_354", ("functions", "functions1"), old)

    # Bug: a primary older than a week went while the shards beside it stayed, so Metal opened a store without its first file.
    with open(shared_store, "rb"):  # a process younger than the folder cannot have made it
        # a process that ends while lsof looks leaves the list without an answer
        seen = next((held for held in (open_files(root) for _ in range(20)) if held is not None), None) if mac else None
        assert not mac or seen == {os.getpid(): [shared_store]}, seen
        out = sweep("--runner-caches")
    assert re.search(r"^runner caches: com\.apple\.gpuarchiver: 1 archive folders older than 7 days removed, 3\.0 MiB freed, [0-9.]+ GiB free on the disk afterwards$", out, re.M), out
    assert re.search(r"^runner caches: io\.jage\.engine: 0 overflow files and 1 folders removed, 0\.0 MiB freed, [0-9.]+ GiB free on the disk afterwards$", out, re.M), out
    assert files(metal) == ["32024/libraries.data", "32024/libraries.list", "32024/libraries1.data", "32024/libraries1.list"], files(metal)
    assert not (metal / "16777235_354").exists() and (metal / "32023").is_symlink() and len(files(foreign)) == 2
    assert sorted(p.name for p in archives.iterdir()) == ["gpuarchiver-link", "gpuarchiver-new", "unrelated"]

    # Over the cap the overflow shards go first and the primaries stay; what is still too much goes by whole folders, the longest unused first.
    store(abi, ("libraries1", "libraries2"), recent, 1024 ** 2)
    with (tool / LIVE_LOCK_NAME).open("rb") as live:
        fcntl.flock(live, fcntl.LOCK_SH)
        assert "in use, kept" in sweep("--runner-caches") and len(files(abi)) == 6
    out = sweep("--runner-caches")
    assert "runner caches: io.jage.engine: 4 overflow files and 0 folders removed, 4.0 MiB freed, " in out, out
    assert files(abi) == ["libraries.data", "libraries.list"], files(abi)
    store(abi, ("libraries",), recent - 60, 500)
    store(functions, ("functions",), recent, 100)
    sweep("--runner-caches")
    assert not abi.exists() and len(files(functions)) == 2, files(metal)
    assert all(len(files(other / "com.apple.metal")) == 6 for other in others), "a store another project's runs use is kept"

    # Bug: taking the overflow files out made their folder look used just now, so the folder in use went and the unused one stayed.
    unused, six_days = metal / "31001", now - 6 * 86400
    store(unused, ("libraries", "libraries1"), six_days, 500)
    sweep("--runner-caches")
    assert not unused.exists() and len(files(functions)) == 2, files(metal)
    store(unused, ("libraries", "libraries1"), six_days, 300)
    sweep("--runner-caches")
    assert files(unused) == ["libraries.data", "libraries.list"] and abs(dir_size_and_mtime(unused)[1] - six_days) < 2

    # Bug: a file or folder another process took away during the sweep ended the gate's first step with a traceback.
    closed = metal / "32022"
    store(closed, ("libraries",), old)
    closed.chmod(0)
    try:
        sweep("--runner-caches")
    finally:
        if closed.exists():
            closed.chmod(0o700)


def _run_sweep_and_check_selftests(root: pathlib.Path) -> None:
    # 1. Binary plist verification rules and native work dir default (platform-independent).
    good_tool = parse_otool_plist(
        '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict>'
        '<key>CFBundleIdentifier</key><string>io.jage.engine</string>'
        '<key>NSMicrophoneUsageDescription</key><string>Voice chat</string></dict></plist>'
    )
    bad_tool_name = parse_otool_plist(
        '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict>'
        '<key>CFBundleIdentifier</key><string>io.jage.engine</string>'
        '<key>CFBundleName</key><string>JAGE</string></dict></plist>'
    )
    good_test = parse_otool_plist(
        '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict>'
        '<key>CFBundleIdentifier</key><string>de.silentfuture.jage-test.jage-rhi-tests</string></dict></plist>'
    )
    assert verify_binary_plist("tool", "jage", TOOL_BUNDLE_ID, good_tool) is None
    assert verify_binary_plist("tool", "jage", TOOL_BUNDLE_ID, {"CFBundleIdentifier": TOOL_BUNDLE_ID}) is not None
    assert verify_binary_plist("tool", "jage", TOOL_BUNDLE_ID, bad_tool_name) is not None
    assert verify_binary_plist("player", "jage-player", "NONE", None) is None
    assert verify_binary_plist("player", "jage-player", "NONE", good_test) is not None
    assert verify_binary_plist("test", "jage_rhi_tests", "de.silentfuture.jage-test.jage-rhi-tests", good_test) is None
    assert verify_binary_plist("test", "jage_rhi_tests", "de.silentfuture.jage-test.jage-rhi-tests", None) is not None
    # Bug: on Windows the sweep never looked into the folder of a second user of the machine.
    others, sid = root / "others" / "native-work", "S-1-5-21-1-2-3-1001"
    assert native_work_dir_of_sid(others, sid) == others
    beside = others.with_name("native-work-c169ebe5")
    beside.mkdir(parents=True)
    assert native_work_dir_of_sid(others, sid) == beside and native_work_dir_of_sid(others, "") == others and native_work_dir_of_sid(others, sid + "4") == others
    if os.name == "nt":
        sid = windows_user_sid()
        assert sid.startswith("S-1-5-") and default_native_work_dir() == native_work_dir_of_sid(default_native_work_dir().with_name("jage-native"), sid)
    else:
        # Bug: the sweep looked into the shared folder only, so the folder of a second user of the machine grew without an end.
        assert default_native_work_dir() == own_native_work_dir(pathlib.Path("/tmp/jage-native"))
        root.mkdir(parents=True, exist_ok=True)
        shared = root / "native-work"
        beside = root / f"native-work-{os.geteuid()}"
        assert own_native_work_dir(shared) == shared
        shared.mkdir()
        assert own_native_work_dir(shared) == shared
        shared.rmdir()
        shared.write_text("not this user's folder")
        assert own_native_work_dir(shared) == beside
        shared.unlink()

    # 2. Snapshot, growth reporting, gpuarchiver increase, and class/aggregate cap checks (platform-independent).
    check_darwin = root / "check-darwin"
    check_darwin.mkdir(parents=True, exist_ok=True)
    c_tool = check_darwin / TOOL_BUNDLE_ID
    _write_sized(c_tool / "com.apple.metal" / "32024" / "libraries.data", 5000)
    c_a = check_darwin / f"{TEST_BUNDLE_PREFIX}cap-a"
    c_b = check_darwin / f"{TEST_BUNDLE_PREFIX}cap-b"
    _write_sized(c_a / "com.apple.metal" / "32024" / "libraries.data", 400)
    _write_sized(c_a / "com.apple.metal" / "32024_ShaderValidation" / "libraries.data", 500)
    _write_sized(c_b / "com.apple.metal" / "32024" / "libraries.data", 400)
    snap_path = root / "snap.json"
    snap_path.write_text(json.dumps(take_snapshot(check_darwin), indent=2), encoding="utf-8")

    findings, info = check_against_snapshot(snap_path, check_darwin, 1000, 2000, 10_000)
    assert findings == [], f"expected clean check, got {findings}"
    assert info["growth_lines"] == []

    # Growth against mismatched snapshot: existing folder grows and a new test folder appears.
    _write_sized(c_a / "com.apple.metal" / "32024" / "libraries.data", 650)
    c_new = check_darwin / f"{TEST_BUNDLE_PREFIX}fresh"
    _write_sized(c_new / "com.apple.metal" / "32024" / "libraries.data", 250)
    findings, info = check_against_snapshot(snap_path, check_darwin, 1000, 2000, 10_000)
    assert findings == [], f"expected clean check within caps, got {findings}"
    growth_text = "\n".join(info["growth_lines"])  # type: ignore[arg-type]
    assert f"grow {TEST_BUNDLE_PREFIX}cap-a" in growth_text and "+250 B" in growth_text
    assert f"new  {TEST_BUNDLE_PREFIX}fresh" in growth_text and "+250 B" in growth_text

    # Leftover gpuarchiver-* and count increase above snapshot fail.
    _write_sized(c_tool / "com.apple.gpuarchiver" / "gpuarchiver-leaked" / "x", 10)
    findings, _ = check_against_snapshot(snap_path, check_darwin, 1000, 2000, 10_000)
    assert any(TOOL_BUNDLE_ID in f and "increased from 0 to 1" in f for f in findings), findings
    assert any(TOOL_BUNDLE_ID in f and "leftover gpuarchiver" in f for f in findings), findings
    shutil.rmtree(c_tool / "com.apple.gpuarchiver" / "gpuarchiver-leaked")

    _write_sized(c_a / "com.apple.gpuarchiver" / "gpuarchiver-test" / "x", 10)
    findings, _ = check_against_snapshot(snap_path, check_darwin, 1000, 2000, 10_000)
    assert any(f"{TEST_BUNDLE_PREFIX}cap-a" in f and "increased from 0 to 1" in f for f in findings), findings
    assert any(f"{TEST_BUNDLE_PREFIX}cap-a" in f and "leftover gpuarchiver" in f for f in findings), findings
    shutil.rmtree(c_a / "com.apple.gpuarchiver" / "gpuarchiver-test")

    # A gpuarchiver-* folder from before the snapshot (left by another session) never fails, listed or older; one made during the job does.
    for bdir, label in ((c_tool, TOOL_BUNDLE_ID), (c_a, f"{TEST_BUNDLE_PREFIX}cap-a")):
        stale_ga = bdir / "com.apple.gpuarchiver" / "gpuarchiver-stale"
        _write_sized(stale_ga / "x", 10)
        _set_tree_mtime(stale_ga, time.time() - 3600)
        stale_snap = root / "stale-snap.json"
        stale_snap.write_text(json.dumps(take_snapshot(check_darwin), indent=2), encoding="utf-8")
        findings, _ = check_against_snapshot(stale_snap, check_darwin, 1000, 2000, 10_000)
        assert not any("gpuarchiver" in f for f in findings), f"stale listed folder of {label} must pass: {findings}"
        unlisted = json.loads(stale_snap.read_text(encoding="utf-8"))
        ent = unlisted["tool"] if bdir == c_tool else unlisted["tests"][bdir.name]
        ent["gpuarchiver_names"] = []
        stale_snap.write_text(json.dumps(unlisted, indent=2), encoding="utf-8")
        findings, _ = check_against_snapshot(stale_snap, check_darwin, 1000, 2000, 10_000)
        assert not any("gpuarchiver" in f for f in findings), f"stale folder older than the snapshot of {label} must pass: {findings}"
        stale_snap.write_text(json.dumps(take_snapshot(check_darwin), indent=2), encoding="utf-8")
        made = json.loads(stale_snap.read_text(encoding="utf-8"))
        made["taken_at"] = float(made.get("taken_at", time.time())) - 1.0
        stale_snap.write_text(json.dumps(made, indent=2), encoding="utf-8")
        _write_sized(bdir / "com.apple.gpuarchiver" / "gpuarchiver-made" / "x", 10)
        findings, _ = check_against_snapshot(stale_snap, check_darwin, 1000, 2000, 10_000)
        assert any(label in f and "leftover gpuarchiver" in f and "gpuarchiver-made" in f for f in findings), findings
        assert not any("gpuarchiver-stale" in f for f in findings), findings
        shutil.rmtree(bdir / "com.apple.gpuarchiver")

    # A folder a process outside the job made during it does not fail the job and is named on its own line; the job's own processes' folders and any that name nobody still fail it.
    job_checkout = root / "job-checkout"
    job_lane = root / "job-lane-temp"
    other_checkout = root / "other-checkout"
    for d in (job_checkout / "build", job_lane, other_checkout / "build"):
        d.mkdir(parents=True, exist_ok=True)
    job_link = root / "job-checkout-link"
    if not job_link.exists():
        job_link.symlink_to(job_checkout, target_is_directory=True)
    roots = [job_checkout, job_lane]
    # A root spelled in another case names the same folder where the file system folds case.
    upper = root / "JOB-CHECKOUT"
    other_case = [("gpuarchiver-job-case", f"pid=6\nexe={upper}/build/jage\ntmp={other_checkout}/tmp\n")] if upper.exists() else []
    other_note = f"pid=4242\nexe={other_checkout}/build/jage_player_tests\ntmp={other_checkout}/tmp\n"
    for bdir, label in ((c_tool, TOOL_BUNDLE_ID), (c_a, f"{TEST_BUNDLE_PREFIX}cap-a")):
        ga_dir = bdir / "com.apple.gpuarchiver"
        owner_snap = root / "owner-snap.json"
        owner_snap.write_text(json.dumps(take_snapshot(check_darwin), indent=2), encoding="utf-8")
        shifted = json.loads(owner_snap.read_text(encoding="utf-8"))
        shifted["taken_at"] = float(shifted.get("taken_at", time.time())) - 1.0
        owner_snap.write_text(json.dumps(shifted, indent=2), encoding="utf-8")

        def make_folder(name: str, note: str | None) -> None:
            _write_sized(ga_dir / name / "x", 10)
            if note is not None:
                (ga_dir / name / OWNER_FILE_NAME).write_text(note, encoding="utf-8")

        make_folder("gpuarchiver-other", other_note)
        findings, info = check_against_snapshot(owner_snap, check_darwin, 1000, 2000, 10_000, job_roots=roots)
        assert not any("gpuarchiver" in f for f in findings), f"a folder another checkout's process made must pass in {label}: {findings}"
        named = [ln for ln in info["growth_lines"] if "gpuarchiver-other" in ln]  # type: ignore[union-attr]
        assert len(named) == 1 and "other process, not counted" in named[0] and "pid 4242" in named[0] and label in named[0], named
        findings, _ = check_against_snapshot(owner_snap, check_darwin, 1000, 2000, 10_000)
        assert any(label in f and "leftover gpuarchiver" in f and "gpuarchiver-other" in f for f in findings), f"without the job's roots every folder counts: {findings}"
        for name, note in (
            ("gpuarchiver-job-exe", f"pid=1\nexe={job_checkout}/build/jage_player_tests\ntmp={other_checkout}/tmp\n"),
            ("gpuarchiver-job-link", f"pid=2\nexe={job_link}/build/jage_player_tests\ntmp={other_checkout}/tmp\n"),
            ("gpuarchiver-job-temp", f"pid=3\nexe={other_checkout}/installed/jage\ntmp={job_lane}/jage-p-1\n"),
            ("gpuarchiver-unnamed", None),
            ("gpuarchiver-no-paths", "pid=5\n"),
            ("gpuarchiver-exe-only", f"pid=8\nexe={other_checkout}/build/jage_player_tests\ntmp=\n"),
            ("gpuarchiver-tmp-only", f"pid=9\ntmp={other_checkout}/tmp\n"),
            ("gpuarchiver-relative", f"pid=10\nexe=jage\ntmp={other_checkout}/tmp\n"),
            ("gpuarchiver-empty", ""),
            *other_case,
        ):
            make_folder(name, note)
            findings, _ = check_against_snapshot(owner_snap, check_darwin, 1000, 2000, 10_000, job_roots=roots)
            assert any(label in f and "leftover gpuarchiver" in f and name in f for f in findings), f"{name} must fail the job in {label}: {findings}"
            assert not any("gpuarchiver-other" in f for f in findings), findings
            assert any(f"{label}: gpuarchiver count increased from 0 to 1 against snapshot" in f for f in findings), findings
            shutil.rmtree(ga_dir / name)
        # the command: exit 0 beside a folder of another process, exit 1 once one of the job's lies there too
        argv = ["check_test_caches.py", "--check", str(owner_snap), "--darwin-cache-dir", str(check_darwin), "--job-root", str(job_checkout), "--job-root", str(job_lane)]
        for note, want in ((f"pid=7\nexe={job_lane}/x\ntmp={job_lane}\n", 1), (None, 1)):
            make_folder("gpuarchiver-cli", note)
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = main(argv)
            assert rc == want and "gpuarchiver-cli" in out.getvalue(), (rc, out.getvalue())
            shutil.rmtree(ga_dir / "gpuarchiver-cli")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = main(argv)
        assert rc == 0 and "other process, not counted" in out.getvalue() and "gpuarchiver-other" in out.getvalue(), (rc, out.getvalue())
        shutil.rmtree(ga_dir)

    # Unvalidated class cap overflow fails --check.
    findings, _ = check_against_snapshot(snap_path, check_darwin, 500, 2000, 10_000)
    assert any(f"{TEST_BUNDLE_PREFIX}cap-a" in f and "unvalidated Metal cache" in f for f in findings), findings

    # _ShaderValidation class cap overflow fails --check.
    findings, _ = check_against_snapshot(snap_path, check_darwin, 1000, 400, 10_000)
    assert any(f"{TEST_BUNDLE_PREFIX}cap-a" in f and "_ShaderValidation Metal cache" in f for f in findings), findings

    # Post-run overrun with trim: the folder is trimmed under its cap, one warning line, no finding.
    trim_snap = root / "trim-snap.json"
    trim_darwin = root / "trim-darwin"
    t_trim = trim_darwin / f"{TEST_BUNDLE_PREFIX}trim-a"
    _write_sized(t_trim / "com.apple.metal" / "32024" / "libraries.data", 100)
    trim_snap.write_text(json.dumps(take_snapshot(trim_darwin), indent=2), encoding="utf-8")
    _write_sized(t_trim / "com.apple.metal" / "32024" / "libraries1.data", 900)
    findings, info = check_against_snapshot(trim_snap, trim_darwin, 500, 2000, 10_000, trim=True)
    assert findings == [], findings
    assert len(info["warnings"]) == 1 and f"{TEST_BUNDLE_PREFIX}trim-a" in info["warnings"][0] and "trimmed" in info["warnings"][0], info["warnings"]  # type: ignore[arg-type]
    assert sum(dir_size_and_mtime(d)[0] for d in metal_class_dirs(t_trim)["unvalidated"]) <= 500
    findings, info = check_against_snapshot(trim_snap, trim_darwin, 500, 2000, 10_000, trim=True)
    assert findings == [] and info["warnings"] == []

    # Aggregate cap overflow fails --check while every per-class total stays under its own cap.
    findings, _ = check_against_snapshot(snap_path, check_darwin, 1000, 2000, 1200)
    assert any(f"aggregate {TEST_BUNDLE_PREFIX}* Metal cache" in f for f in findings), findings

    # Disk floor: above the floor nothing is listed; below it the message names the volume and the largest Metal caches, the biggest first.
    floor_darwin = root / "floor-darwin"
    gib = 1024 ** 3
    _write_sized(floor_darwin / "com.apple.metal" / "32024" / "libraries.data", 3000)
    _write_sized(floor_darwin / "com.apple.gpuarchiver" / "gpuarchiver-aa" / "x", 700)
    _write_sized(floor_darwin / f"{GAME_BUNDLE_PREFIX}jage-test-game" / "com.apple.metal" / "32024" / "libraries.data", 9000)
    _write_sized(floor_darwin / f"{TEST_BUNDLE_PREFIX}small" / "com.apple.metal" / "32024" / "libraries.data", 100)
    _write_sized(floor_darwin / "no-metal-folder" / "module.cache", 99_999)
    ok_lines, ok_info = check_disk_floor(floor_darwin, 40 * gib, free_bytes=40 * gib)
    assert ok_lines == [] and ok_info["free_bytes"] == 40 * gib
    low_lines, low_info = check_disk_floor(floor_darwin, 40 * gib, free_bytes=40 * gib - 1)
    assert len(low_lines) == 3, low_lines
    assert "40.0 GiB free" in low_lines[0] and "floor of 40 GiB" in low_lines[0], low_lines[0]
    want_largest = [f"{GAME_BUNDLE_PREFIX}jage-test-game", "com.apple.metal", "com.apple.gpuarchiver", f"{TEST_BUNDLE_PREFIX}small"]
    assert low_info["largest"] == want_largest, low_info
    assert all(name in low_lines[1] for name in want_largest), low_lines[1]
    assert low_info["metal_bytes"] == 3000 + 700 + 9000 + 100, low_info
    empty_lines, _ = check_disk_floor(root / "no-such-cache-dir", 40 * gib, free_bytes=0)
    assert len(empty_lines) == 2 and "disk floor" in empty_lines[0], empty_lines
    assert main(["check_test_caches.py", "--disk-floor", "--floor-gib", "0", "--darwin-cache-dir", str(floor_darwin)]) == 0

    # Without flock (Windows), try_lock_exclusive returns None and --sweep exits 0 without deleting anything.
    if fcntl is None:
        assert try_lock_exclusive(c_a / ".jage-live", create=True) is None
        assert main(["check_test_caches.py", "--sweep", "--darwin-cache-dir", str(check_darwin)]) == 0
        assert (c_a / "com.apple.metal" / "32024" / "libraries.data").exists()
        return

    _test_runner_caches(root / "runner-caches")

    # 3. POSIX flock sweep, lock, warning, aggregate eviction and native sweep cases.
    darwin = root / "darwin-cache"
    darwin.mkdir(parents=True, exist_ok=True)
    now = time.time()

    # Tool folder: skipped while .jage-live is held, then sweeps stale gpuarchiver-* once released while never capping Metal.
    tool_dir = darwin / TOOL_BUNDLE_ID
    _write_sized(tool_dir / "com.apple.gpuarchiver" / "gpuarchiver-stale" / "a", 64)
    _write_sized(tool_dir / "com.apple.metal" / "32024" / "libraries.data", 5000)
    tool_lock_path = tool_dir / ".jage-live"
    tool_lock_path.write_bytes(b"")
    tool_fd = os.open(str(tool_lock_path), os.O_RDONLY)
    try:
        fcntl.flock(tool_fd, fcntl.LOCK_SH)
        res_tool_locked = sweep_caches(
            darwin_cache_dir=darwin,
            user_cache_dir=None,
            native_work_dir=None,
            unvalidated_cap_bytes=1000,
            validated_cap_bytes=2000,
            aggregate_cap_bytes=100_000,
            native_max_age_days=30,
            now=now,
        )
        assert (tool_dir / "com.apple.gpuarchiver" / "gpuarchiver-stale").exists()
        assert res_tool_locked["locked_skipped"] == 1
    finally:
        os.close(tool_fd)

    # Overflow-first eviction in unvalidated class without touching _ShaderValidation or unknown files.
    t_ovf = darwin / f"{TEST_BUNDLE_PREFIX}overflow"
    _write_sized(t_ovf / "com.apple.gpuarchiver" / "gpuarchiver-1" / "f", 32)
    _write_sized(t_ovf / "com.apple.metal" / "32024" / "libraries.data", 600)
    _write_sized(t_ovf / "com.apple.metal" / "32024" / "libraries1.data", 700)
    _write_sized(t_ovf / "com.apple.metal" / "32024" / "functions2.list", 200)
    _write_sized(t_ovf / "com.apple.metal" / "32024" / "unknown.bin", 100)
    _write_sized(t_ovf / "com.apple.metal" / "32024_ShaderValidation" / "libraries.data", 1500)

    # Class after overflow eviction exceeds cap: emits ONE Warning naming folder/class/size/cap and resets only that class.
    t_pri = darwin / f"{TEST_BUNDLE_PREFIX}primary-big"
    _write_sized(t_pri / "com.apple.metal" / "32024" / "libraries.data", 1200)
    _write_sized(t_pri / "com.apple.metal" / "32024" / "libraries1.data", 300)
    _write_sized(t_pri / "com.apple.metal" / "32024_ShaderValidation" / "libraries.data", 1400)

    # Live .jage-live lock held: folder completely skipped by sweep.
    t_live = darwin / f"{TEST_BUNDLE_PREFIX}live-holder"
    _write_sized(t_live / "com.apple.gpuarchiver" / "gpuarchiver-live" / "f", 32)
    _write_sized(t_live / "com.apple.metal" / "32024" / "libraries.data", 5000)
    live_lock_path = t_live / ".jage-live"
    live_lock_path.write_bytes(b"")
    live_fd = os.open(str(live_lock_path), os.O_RDONLY)
    fcntl.flock(live_fd, fcntl.LOCK_SH)

    try:
        res = sweep_caches(
            darwin_cache_dir=darwin,
            user_cache_dir=None,
            native_work_dir=None,
            unvalidated_cap_bytes=1000,
            validated_cap_bytes=2000,
            aggregate_cap_bytes=100_000,
            native_max_age_days=30,
            now=now,
        )
        # Tool folder (now unlocked): gpuarchiver removed, Metal untouched despite 5000 > 1000.
        assert not (tool_dir / "com.apple.gpuarchiver" / "gpuarchiver-stale").exists()
        assert (tool_dir / "com.apple.metal" / "32024" / "libraries.data").exists()

        # Overflow test folder: gpuarchiver and overflow shards removed, primary + unknown + validated intact.
        assert not (t_ovf / "com.apple.gpuarchiver" / "gpuarchiver-1").exists()
        assert not (t_ovf / "com.apple.metal" / "32024" / "libraries1.data").exists()
        assert not (t_ovf / "com.apple.metal" / "32024" / "functions2.list").exists()
        assert (t_ovf / "com.apple.metal" / "32024" / "libraries.data").exists()
        assert (t_ovf / "com.apple.metal" / "32024" / "unknown.bin").exists()
        assert (t_ovf / "com.apple.metal" / "32024_ShaderValidation" / "libraries.data").exists()

        # Primary-big folder: unvalidated reset + Warning emitted, _ShaderValidation untouched.
        assert not (t_pri / "com.apple.metal" / "32024").exists()
        assert (t_pri / "com.apple.metal" / "32024_ShaderValidation" / "libraries.data").exists()
        warnings = res["warnings"]
        assert isinstance(warnings, list) and len(warnings) == 1
        assert f"{TEST_BUNDLE_PREFIX}primary-big" in warnings[0] and "class=unvalidated" in warnings[0]
        assert "class after overflow eviction exceeds cap" in warnings[0]

        # Locked folder: completely untouched.
        assert (t_live / "com.apple.gpuarchiver" / "gpuarchiver-live").exists()
        assert (t_live / "com.apple.metal" / "32024" / "libraries.data").exists()

        # Aggregate cap eviction: oldest unlocked goes first, locked folder never evicted, .jage-live inode preserved.
        t_old = darwin / f"{TEST_BUNDLE_PREFIX}agg-old"
        t_new = darwin / f"{TEST_BUNDLE_PREFIX}agg-new"
        _write_sized(t_old / "com.apple.metal" / "32024" / "libraries.data", 800)
        _write_sized(t_old / "extra-file", 16)
        old_lock = t_old / ".jage-live"
        old_lock.write_bytes(b"")
        ino_before = old_lock.stat().st_ino
        probe_fd = os.open(str(old_lock), os.O_RDONLY)
        _write_sized(t_new / "com.apple.metal" / "32024" / "libraries.data", 800)
        (t_new / ".jage-live").write_bytes(b"")

        # Set every folder and .jage-live mtime explicitly relative to now (t_live oldest overall, t_old oldest unlocked).
        _set_tree_mtime(t_live, now - 10_000)
        _set_tree_mtime(t_old, now - 5_000)
        _set_tree_mtime(t_ovf, now - 100)
        _set_tree_mtime(t_pri, now - 100)
        _set_tree_mtime(t_new, now - 10)

        try:
            # --check skips live-locked folders instead of failing on another live session.
            live_snap = root / "live-snap.json"
            live_snap.write_text(json.dumps({"tool": {"present": False, "gpuarchiver_count": 0, "metal_bytes": 0}, "tests": {}}, indent=2), encoding="utf-8")
            live_findings, live_info = check_against_snapshot(live_snap, darwin, 10_000, 10_000, 100_000)
            assert live_findings == [], f"live-locked folder must not fail --check: {live_findings}"
            assert t_live.name in live_info["live_skipped"]  # type: ignore[operator]
            assert any(f"live, skipped {t_live.name}" in line for line in live_info["growth_lines"])  # type: ignore[union-attr]

            # Aggregate: live (5032) + ovf (2200) + pri (1400) + old (816) + new (800) = 10248; cap 9500 evicts t_old only.
            # Prove LOCK_EX is held across every child removal inside t_old.
            orig_rmtree = shutil.rmtree
            agg_lock_checks: list[bool] = []

            def checked_agg_rmtree(path, *a, **kw):
                p = pathlib.Path(path)
                if p.parent == t_old:
                    assert old_lock.exists(), ".jage-live must exist while removing child"
                    fd_probe = try_lock_exclusive(old_lock, create=False)
                    agg_lock_checks.append(fd_probe is None)
                    if fd_probe is not None:
                        release_lock(fd_probe)
                return orig_rmtree(path, *a, **kw)

            shutil.rmtree = checked_agg_rmtree  # type: ignore[assignment]
            try:
                res_agg = sweep_caches(
                    darwin_cache_dir=darwin,
                    user_cache_dir=None,
                    native_work_dir=None,
                    unvalidated_cap_bytes=10_000,
                    validated_cap_bytes=10_000,
                    aggregate_cap_bytes=9500,
                    native_max_age_days=30,
                    now=now,
                )
            finally:
                shutil.rmtree = orig_rmtree  # type: ignore[assignment]
            assert agg_lock_checks and all(agg_lock_checks), f"LOCK_EX must be held across aggregate child removal: {agg_lock_checks}"
            assert not (t_old / "com.apple.metal").exists(), "oldest unlocked folder contents must be evicted under aggregate cap"
            assert not (t_old / "extra-file").exists(), "non-.jage-live children must be removed under aggregate cap"
            assert old_lock.exists(), ".jage-live must never be unlinked during aggregate eviction"
            assert old_lock.stat().st_ino == ino_before, ".jage-live inode must remain identical after eviction"
            assert os.fstat(probe_fd).st_ino == old_lock.stat().st_ino
            fcntl.flock(probe_fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
            assert try_lock_exclusive(old_lock, create=False) is None, "pre-opened fd locking same inode must block next sweep"
            assert (t_new / "com.apple.metal" / "32024" / "libraries.data").exists()
            assert (t_live / "com.apple.metal" / "32024" / "libraries.data").exists()
            assert res_agg["aggregate_evicted"] == 1
        finally:
            os.close(probe_fd)
    finally:
        os.close(live_fd)

    # 3b. Built games: the test game's folder (named) and games holding .jage-live count into the aggregate and go oldest first;
    #     a locked game and a folder that is neither (no lock file, other name) stay; --check counts the games into the aggregate.
    games_darwin = root / "games-darwin"
    g_test = games_darwin / f"{GAME_BUNDLE_PREFIX}jage-test-game"
    g_live = games_darwin / "com.mygame.mygame"
    g_locked = games_darwin / "com.relgame.relgame"
    g_foreign = games_darwin / "com.vendor.app"
    t_exe = games_darwin / f"{TEST_BUNDLE_PREFIX}some-tests"
    _write_sized(g_test / "com.apple.metal" / "32024" / "libraries.data", 3000)
    _write_sized(g_test / "com.apple.gpuarchiver" / "gpuarchiver-old" / "x", 16)
    (g_test / LIVE_LOCK_NAME).write_bytes(b"")
    g_named = games_darwin / f"{GAME_BUNDLE_PREFIX}legacy"
    _write_sized(g_named / "com.apple.metal" / "32024" / "libraries.data", 10)
    _write_sized(g_live / "com.apple.metal" / "32024" / "libraries.data", 2000)
    (g_live / LIVE_LOCK_NAME).write_bytes(b"")
    _write_sized(g_locked / "com.apple.metal" / "32024" / "libraries.data", 1000)
    (g_locked / LIVE_LOCK_NAME).write_bytes(b"")
    _write_sized(g_foreign / "com.apple.metal" / "32024" / "libraries.data", 9000)
    _write_sized(t_exe / "com.apple.metal" / "32024" / "libraries.data", 500)
    _set_tree_mtime(g_test, now - 9000)
    _set_tree_mtime(g_live, now - 8000)
    _set_tree_mtime(g_locked, now - 20000)
    _set_tree_mtime(t_exe, now - 100)
    _set_tree_mtime(g_named, now - 50)
    assert [d.name for d in list_game_dirs(games_darwin)] == sorted([g_locked.name, g_live.name, g_test.name, g_named.name]), "games are the named folders and those holding .jage-live"
    games_snap = root / "games-snap.json"
    games_snap.write_text(json.dumps(take_snapshot(games_darwin), indent=2), encoding="utf-8")
    game_findings, game_info = check_against_snapshot(games_snap, games_darwin, 10_000, 10_000, 5400)
    assert any(f"aggregate {TEST_BUNDLE_PREFIX}*" in f and "(built games " in f for f in game_findings), game_findings
    assert game_info["aggregate_bytes"] >= 3000 + 2000 + 1000 + 500 + 10, game_info
    locked_fd = os.open(str(g_locked / LIVE_LOCK_NAME), os.O_RDONLY)
    try:
        fcntl.flock(locked_fd, fcntl.LOCK_SH)
        game_res = sweep_caches(
            darwin_cache_dir=games_darwin,
            user_cache_dir=None,
            native_work_dir=None,
            unvalidated_cap_bytes=10_000,
            validated_cap_bytes=10_000,
            aggregate_cap_bytes=5000,
            native_max_age_days=30,
            now=now,
            aggregate_headroom_bytes=0,
        )
        assert game_res["game_folders"] == 4 and game_res["locked_skipped"] == 1, game_res
        assert not (g_test / "com.apple.gpuarchiver").exists(), "stale gpuarchiver-* of a game go with its eviction"
        assert not (g_test / "com.apple.metal").exists() and (g_test / LIVE_LOCK_NAME).exists(), "the oldest unlocked game is emptied, its lock file stays"
        assert (g_live / "com.apple.metal" / "32024" / "libraries.data").exists(), "the next older unlocked game stays once the aggregate is under the cap"
        assert (g_locked / "com.apple.metal" / "32024" / "libraries.data").exists(), "a live game is never evicted"
        assert (t_exe / "com.apple.metal" / "32024" / "libraries.data").exists(), "the newest test executable stays once the aggregate is under the cap"
        assert (g_foreign / "com.apple.metal" / "32024" / "libraries.data").exists(), "a folder that is no game and no test executable is never touched"
        assert game_res["aggregate_evicted"] == 1, game_res
        game_findings, game_info = check_against_snapshot(games_snap, games_darwin, 10_000, 10_000, 5400)
        assert not any("aggregate" in f for f in game_findings), game_findings
        assert any(f"live, skipped {g_locked.name}" in line for line in game_info["growth_lines"]), game_info  # type: ignore[union-attr]
    finally:
        os.close(locked_fd)

    # 3b2. Test and game folders get the same per-class and aggregate bounds, oldest unlocked first; a held folder stays, and the tool's folder is no game.
    fam_darwin = root / "fam-darwin"
    f_keep = fam_darwin / f"{TEST_BUNDLE_PREFIX}keep-tests"
    f_old = fam_darwin / f"{TEST_BUNDLE_PREFIX}old-tests"
    f_held = fam_darwin / f"{TEST_BUNDLE_PREFIX}held-tests"
    f_big = fam_darwin / f"{TEST_BUNDLE_PREFIX}big-tests"
    f_game = fam_darwin / f"{GAME_BUNDLE_PREFIX}jage-test-game"
    f_tool = fam_darwin / TOOL_BUNDLE_ID
    for folder, size, age in ((f_keep, 500, 100), (f_old, 4000, 20000), (f_held, 3000, 30000), (f_big, 12000, 50), (f_game, 2000, 10000), (f_tool, 3000, 40000)):
        _write_sized(folder / "com.apple.metal" / "32024" / "libraries.data", size)
        _set_tree_mtime(folder, now - age)
    held_lock = f_held / LIVE_LOCK_NAME
    held_lock.write_bytes(b"")
    (f_tool / LIVE_LOCK_NAME).write_bytes(b"")
    assert [d.name for d in list_jage_bundle_dirs(fam_darwin)[1]] == sorted([f_keep.name, f_old.name, f_held.name, f_big.name])
    assert [d.name for d in list_game_dirs(fam_darwin)] == [f_game.name], "a tool folder holding its lock name is no game"
    fam_snap = root / "fam-snap.json"
    fam_snap.write_text(json.dumps(take_snapshot(fam_darwin), indent=2), encoding="utf-8")
    fam_findings, fam_info = check_against_snapshot(fam_snap, fam_darwin, 10_000, 10_000, 6000)
    assert fam_info["aggregate_bytes"] == 500 + 4000 + 3000 + 12000 + 2000, fam_info
    assert any(f"aggregate {TEST_BUNDLE_PREFIX}*" in f for f in fam_findings), fam_findings
    held_fd = os.open(str(held_lock), os.O_RDONLY)
    try:
        fcntl.flock(held_fd, fcntl.LOCK_SH)
        fam_res = sweep_caches(
            darwin_cache_dir=fam_darwin,
            user_cache_dir=None,
            native_work_dir=None,
            unvalidated_cap_bytes=10_000,
            validated_cap_bytes=10_000,
            aggregate_cap_bytes=6000,
            native_max_age_days=30,
            now=now,
        )
        assert fam_res["classes_reset"] == 1 and fam_res["aggregate_evicted"] == 1 and fam_res["locked_skipped"] == 1, fam_res
        assert not (f_big / "com.apple.metal" / "32024").exists(), "a class over its cap is reset"
        assert not (f_old / "com.apple.metal").exists() and (f_old / LIVE_LOCK_NAME).exists(), "the oldest unlocked folder is emptied, its lock file stays"
        assert (f_game / "com.apple.metal" / "32024" / "libraries.data").exists(), "eviction stops once the aggregate is under the cap"
        assert (f_held / "com.apple.metal" / "32024" / "libraries.data").exists(), "a held folder is never touched"
        assert (f_keep / "com.apple.metal" / "32024" / "libraries.data").exists(), "the newest folder stays warm"
        assert (f_tool / "com.apple.metal" / "32024" / "libraries.data").exists(), "the tool's folder keeps its Metal cache"
        fam_findings, fam_info = check_against_snapshot(fam_snap, fam_darwin, 10_000, 10_000, 6000)
        assert any(f"live, skipped {f_held.name}" in line for line in fam_info["growth_lines"]), fam_info  # type: ignore[union-attr]
    finally:
        os.close(held_fd)

    # 3c. Five cold gate runs: a pre-run sweep, then a job that grows every folder by a whole warm set; the aggregate ends every run at or under the cap.
    cold_darwin = root / "cold-darwin"
    cold_cap = 8000
    cold_headroom = 4000
    cold_folders = [cold_darwin / f"{TEST_BUNDLE_PREFIX}cold-{i}" for i in range(4)]
    cold_game = cold_darwin / f"{GAME_BUNDLE_PREFIX}jage-test-game"
    cold_peak = 0
    for run in range(5):
        res_cold = sweep_caches(
            darwin_cache_dir=cold_darwin,
            user_cache_dir=None,
            native_work_dir=None,
            unvalidated_cap_bytes=100_000,
            validated_cap_bytes=100_000,
            aggregate_cap_bytes=cold_cap,
            native_max_age_days=30,
            now=now + run * 100,
            aggregate_headroom_bytes=cold_headroom,
        )
        assert res_cold["warnings"] == []
        for idx, folder in enumerate(cold_folders):
            _write_sized(folder / "com.apple.metal" / f"32024-run{run}" / "libraries.data", 800 + 10 * idx)
            (folder / LIVE_LOCK_NAME).write_bytes(b"")
            _set_tree_mtime(folder, now + run * 100 + idx)
        _write_sized(cold_game / "com.apple.metal" / f"32024-run{run}" / "libraries.data", 800)
        _set_tree_mtime(cold_game, now + run * 100 + 9)
        run_total = sum(dir_size_and_mtime(d)[0] for d in [*cold_folders, cold_game])
        cold_peak = max(cold_peak, run_total)
        assert run_total <= cold_cap, f"run {run}: aggregate {run_total} exceeds cap {cold_cap}"
    assert cold_peak > cold_headroom, "the simulated runs must fill the cache so that the sweeps have work"

    # 4. Native cache sweep: aged unlocked, late-lock (no pre-existing .lock), young, work-locked, sibling native/<key>.lock, orphan <key>.lock.
    user_cache = root / "user-cache"
    native_root = user_cache / ENGINE_USER_FOLDER / "native"
    native_work = root / "native-work"
    native_work.mkdir(parents=True, exist_ok=True)
    old_t = now - 40 * 86400.0
    young_t = now - 5 * 86400.0

    k_old = native_root / "aaaaaaaaaaaaaaaaaaaaaaaa"
    _write_sized(k_old / "done", 8, mtime=old_t)
    _set_tree_mtime(k_old, old_t)
    _write_sized(native_work / "aaaaaaaaaaaaaaaaaaaaaaaa.lock", 16, mtime=old_t)
    _write_sized(native_work / "aaaaaaaaaaaaaaaaaaaaaaaa" / "tmp", 8, mtime=old_t)

    # Late-lock case: aged entry with NO pre-existing <key>.lock; sweep must create and hold LOCK_EX across both rmtrees.
    k_late = native_root / "333333333333333333333333"
    _write_sized(k_late / "done", 8, mtime=old_t)
    _set_tree_mtime(k_late, old_t)
    kw_late = native_work / "333333333333333333333333"
    _write_sized(kw_late / "obj", 8, mtime=old_t)
    late_lock = native_work / "333333333333333333333333.lock"
    assert not late_lock.exists()

    k_young = native_root / "bbbbbbbbbbbbbbbbbbbbbbbb"
    _write_sized(k_young / "done", 8, mtime=young_t)
    _set_tree_mtime(k_young, young_t)
    _write_sized(native_work / "bbbbbbbbbbbbbbbbbbbbbbbb.lock", 16, mtime=young_t)

    k_locked = native_root / "cccccccccccccccccccccccc"
    _write_sized(k_locked / "done", 8, mtime=old_t)
    _set_tree_mtime(k_locked, old_t)
    locked_file = native_work / "cccccccccccccccccccccccc.lock"
    _write_sized(locked_file, 16, mtime=old_t)

    # Sibling native/<key>.lock: one held (skipped), one unlocked (removed with entry).
    k_sib_locked = native_root / "111111111111111111111111"
    _write_sized(k_sib_locked / "done", 8, mtime=old_t)
    _set_tree_mtime(k_sib_locked, old_t)
    sib_locked_file = native_root / "111111111111111111111111.lock"
    _write_sized(sib_locked_file, 16, mtime=old_t)

    k_sib_unlocked = native_root / "222222222222222222222222"
    _write_sized(k_sib_unlocked / "done", 8, mtime=old_t)
    _set_tree_mtime(k_sib_unlocked, old_t)
    sib_unlocked_file = native_root / "222222222222222222222222.lock"
    _write_sized(sib_unlocked_file, 16, mtime=old_t)

    # Orphan <key>.lock files (no cache entry): aged unlocked (+ leftover work dir), young, aged locked.
    orphan_old = native_work / "dddddddddddddddddddddddd.lock"
    _write_sized(orphan_old, 16, mtime=old_t)
    orphan_old_work = native_work / "dddddddddddddddddddddddd"
    _write_sized(orphan_old_work / "crash", 8, mtime=old_t)
    orphan_young = native_work / "eeeeeeeeeeeeeeeeeeeeeeee.lock"
    _write_sized(orphan_young, 16, mtime=young_t)
    orphan_locked = native_work / "ffffffffffffffffffffffff.lock"
    _write_sized(orphan_locked, 16, mtime=old_t)

    nfd = os.open(str(locked_file), os.O_RDONLY)
    sib_fd = os.open(str(sib_locked_file), os.O_RDONLY)
    orp_fd = os.open(str(orphan_locked), os.O_RDONLY)
    try:
        fcntl.flock(nfd, fcntl.LOCK_EX)
        fcntl.flock(sib_fd, fcntl.LOCK_EX)
        fcntl.flock(orp_fd, fcntl.LOCK_EX)
        orig_native_rmtree = shutil.rmtree
        late_lock_checks: list[tuple[str, bool, bool]] = []

        def checked_native_rmtree(path, *a, **kw):
            p = pathlib.Path(path)
            if p in (k_late, kw_late):
                exists = late_lock.exists()
                fd_probe = try_lock_exclusive(late_lock, create=True)
                late_lock_checks.append((p.name, exists, fd_probe is None))
                if fd_probe is not None:
                    release_lock(fd_probe)
            return orig_native_rmtree(path, *a, **kw)

        shutil.rmtree = checked_native_rmtree  # type: ignore[assignment]
        try:
            nres = sweep_native_cache(native_root, native_work, max_age_days=30, now=now)
        finally:
            shutil.rmtree = orig_native_rmtree  # type: ignore[assignment]
        assert len(late_lock_checks) == 2 and all(ex and blk for _, ex, blk in late_lock_checks), (
            f"native sweep must create and hold LOCK_EX across entry and work_dir rmtree: {late_lock_checks}"
        )
        assert not k_old.exists(), "aged unlocked native cache entry must be removed"
        assert not (native_work / "aaaaaaaaaaaaaaaaaaaaaaaa").exists(), "aged native work folder must be removed"
        assert not (native_work / "aaaaaaaaaaaaaaaaaaaaaaaa.lock").exists(), "aged unlocked native lock must be removed"
        assert not k_late.exists() and not kw_late.exists() and not late_lock.exists(), "aged late-lock entry, work dir and lock must be removed"
        assert k_young.exists(), "young native cache entry must be kept"
        assert k_locked.exists(), "aged work-locked native cache entry must be skipped"
        assert k_sib_locked.exists() and sib_locked_file.exists(), "sibling-locked native cache entry must be skipped"
        assert not k_sib_unlocked.exists() and not sib_unlocked_file.exists(), "sibling-unlocked native cache entry and lock must be removed"
        assert not orphan_old.exists() and not orphan_old_work.exists(), "aged unlocked orphan lock and leftover work folder must be removed"
        assert orphan_young.exists(), "young orphan lock must be kept"
        assert orphan_locked.exists(), "aged locked orphan lock must be skipped"
        assert nres["removed_entries"] == 3
        assert nres["removed_locks"] == 5
        assert nres["kept_young"] == 1
        assert nres["skipped_locked"] == 3
    finally:
        os.close(orp_fd)
        os.close(sib_fd)
        os.close(nfd)


def _run_in_scratch(scratch_arg: str | None, tag: str, fn) -> None:
    if scratch_arg:
        root = pathlib.Path(scratch_arg).resolve()
        shutil.rmtree(root, ignore_errors=True)
        root.mkdir(parents=True, exist_ok=True)
        try:
            fn(root)
        finally:
            shutil.rmtree(root, ignore_errors=True)
    else:
        script_dir = str(pathlib.Path(__file__).resolve().parent)
        if script_dir not in sys.path:
            sys.path.insert(0, script_dir)
        import test_temp  # type: ignore[import-not-found]
        with test_temp.temp_dir(tag) as root:
            fn(root)


def self_test(scratch_arg: str | None = None, run_override: bool = True, run_sweep: bool = True) -> int:
    bad_cmake = 'execute_process(COMMAND ${CMAKE_COMMAND} -E env "HOME=${_home}" "${_exe}")\n'
    bad_cmake_data = 'execute_process(COMMAND ${CMAKE_COMMAND} -E env "JAGE_USER_CACHE_DIR=${_home}/cache" "HOME=${_home}" "${_exe}")\n'
    good_cmake = 'execute_process(COMMAND ${CMAKE_COMMAND} -E env "JAGE_USER_CACHE_DIR=${_home}/cache" "JAGE_USER_DATA_DIR=${_home}/data" "HOME=${_home}" "${_exe}")\n'
    bad_cmakelists = 'set_tests_properties(t PROPERTIES ENVIRONMENT "HOME=${_home}")\n'
    bad_cmakelists_data = 'set_tests_properties(t PROPERTIES ENVIRONMENT "HOME=${_home};JAGE_USER_CACHE_DIR=${_home}/cache")\n'
    good_cmakelists = 'set_tests_properties(t PROPERTIES ENVIRONMENT "HOME=${_home};JAGE_USER_CACHE_DIR=${_home}/cache;JAGE_USER_DATA_DIR=${_home}/data")\n'
    bad_set = 'set(ENV{HOME} "${_home}")\nexecute_process(COMMAND "${_exe}")\n'
    bad_set_data = 'set(ENV{HOME} "${_home}")\nset(ENV{JAGE_USER_CACHE_DIR} "${_home}/cache")\nexecute_process(COMMAND "${_exe}")\n'
    good_set = 'set(ENV{HOME} "${_home}")\nset(ENV{JAGE_USER_CACHE_DIR} "${_home}/cache")\nset(ENV{JAGE_USER_DATA_DIR} "${_home}/data")\nexecute_process(COMMAND "${_exe}")\n'
    bad_py = 'env.update(HOME=h, XDG_CACHE_HOME=c, LOCALAPPDATA=l)\n'
    bad_py_data = 'env.pop("JAGE_USER_CACHE_DIR", None)\nenv.update(HOME=h, XDG_CACHE_HOME=c, LOCALAPPDATA=l)\n'
    good_py = 'env.pop("JAGE_USER_CACHE_DIR", None)\nenv.pop("JAGE_USER_DATA_DIR", None)\nenv.update(HOME=h, XDG_CACHE_HOME=c, LOCALAPPDATA=l)\n'
    bad_py_home = 'penv = dict(os.environ, HOME=str(home), APPDATA=str(home))\n'
    good_py_home = 'penv = dict(os.environ, HOME=str(home), APPDATA=str(home), JAGE_USER_CACHE_DIR=str(home / "cache"), JAGE_USER_DATA_DIR=str(home / "data"))\n'
    bad_cpp = 'Env env[] = {{"HOME", {}}, {"XDG_CACHE_HOME", {}}, {"LOCALAPPDATA", {}}};\n'
    bad_cpp_data = 'Env env[] = {{"HOME", {}}, {"XDG_CACHE_HOME", {}}, {"LOCALAPPDATA", {}}, {"JAGE_USER_CACHE_DIR", {}}};\n'
    bad_cpp_home = 'p::set_env("HOME", home);\n'
    good_cpp = 'Env env[] = {{"HOME", {}}, {"XDG_CACHE_HOME", {}}, {"LOCALAPPDATA", {}}, {"JAGE_USER_CACHE_DIR", {}}, {"JAGE_USER_DATA_DIR", {}}};\n'
    guard_cpp_data = 'const EnvGuard cache("JAGE_USER_CACHE_DIR", c), home("HOME", h);\n'
    member_cpp_data = 'env.set("HOME", h);\nenv.set("JAGE_USER_CACHE_DIR", c);\n'
    read_only_cpp = 'if (p::get_env("LOCALAPPDATA", v)) return v;\n'
    bad_sh = 'HOME="$2" "$TESTS" "$3"\n'
    bad_sh_data = 'env -u JAGE_USER_CACHE_DIR HOME="$2" "$TESTS" "$3"\n'
    good_sh = 'env -u JAGE_USER_CACHE_DIR -u JAGE_USER_DATA_DIR HOME="$2" "$TESTS" "$3"\n'
    cleared_sh = '/usr/bin/env -i HOME="$2" PATH=/usr/bin "$TESTS" "$3"\n'

    if run_override:
        assert len(scan_text("engine/build/tests/x.cmake", bad_cmake)) == 2, "bad_cmake must fail cache and data"
        assert len(scan_text("engine/build/tests/x.cmake", bad_cmake_data)) == 1, "bad_cmake_data must fail data"
        assert len(scan_text("engine/build/tests/x.cmake", good_cmake)) == 0, "good_cmake must pass"
        assert len(scan_text("engine/player/tests/CMakeLists.txt", bad_cmakelists)) == 2, "bad_cmakelists must fail cache and data"
        assert len(scan_text("engine/player/tests/CMakeLists.txt", bad_cmakelists_data)) == 1, "bad_cmakelists_data must fail data"
        assert len(scan_text("engine/player/tests/CMakeLists.txt", good_cmakelists)) == 0, "good_cmakelists must pass"
        assert len(scan_text("engine/player/tests/x.cmake", bad_set)) == 2, "bad_set must fail cache and data"
        assert len(scan_text("engine/player/tests/x.cmake", bad_set_data)) == 1, "bad_set_data must fail data"
        assert len(scan_text("engine/player/tests/x.cmake", good_set)) == 0, "good_set must pass"
        assert len(scan_text("engine/player/tests/x.py", bad_py)) == 2, "bad_py must fail cache and data"
        assert len(scan_text("engine/player/tests/x.py", bad_py_data)) == 1, "bad_py_data must fail data"
        assert len(scan_text("engine/player/tests/x.py", good_py)) == 0, "good_py must pass"
        assert len(scan_text("engine/player/tests/x.py", bad_py_home)) == 2, "bad_py_home must fail cache and data"
        assert len(scan_text("engine/player/tests/x.py", good_py_home)) == 0, "good_py_home must pass"
        assert len(scan_text("engine/player/tests/x.cpp", bad_cpp)) == 2, "bad_cpp must fail cache and data"
        assert len(scan_text("engine/player/tests/x.cpp", bad_cpp_data)) == 1, "bad_cpp_data must fail data"
        assert len(scan_text("engine/scripting/tests/x.cpp", bad_cpp_home)) == 2, "bad_cpp_home must fail cache and data"
        assert len(scan_text("engine/player/tests/x.cpp", good_cpp)) == 0, "good_cpp must pass"
        assert len(scan_text("engine/player/tests/x.cpp", guard_cpp_data)) == 1, "guard_cpp_data must fail data"
        assert len(scan_text("engine/player/tests/x.cpp", member_cpp_data)) == 1, "member_cpp_data must fail data"
        assert len(scan_text("engine/player/tests/x.cpp", read_only_cpp)) == 0, "read_only_cpp must pass"
        assert len(scan_text("engine/player/tests/x.cmake", "unset(ENV{HOME})\n")) == 0, "unset_home must pass"
        assert len(scan_text("tools/ci/x.sh", bad_sh)) == 2, "bad_sh must fail cache and data"
        assert len(scan_text("tools/ci/x.sh", bad_sh_data)) == 1, "bad_sh_data must fail data"
        assert len(scan_text("tools/ci/x.sh", good_sh)) == 0, "good_sh must pass"
        assert len(scan_text("tools/ci/x.sh", cleared_sh)) == 0, "cleared_sh must pass"

    def run_all(root: pathlib.Path) -> None:
        if run_override:
            _run_tree_check(root / "guard-tree", bad_py_home, good_py_home, bad_cmakelists, good_cmakelists)
        if run_sweep:
            _run_sweep_and_check_selftests(root / "sweep-tree")

    _run_in_scratch(scratch_arg, "jage-cache-guard-selftest", run_all)
    print("check_test_caches self-test: ok")
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="JAGE test cache guard, sweep and check")
    mode = p.add_mutually_exclusive_group(required=True)
    mode.add_argument("--check-scratch-home", metavar="REPO_ROOT")
    mode.add_argument("--check-binaries", metavar="BUILD_DIR")
    mode.add_argument("--sweep", action="store_true")
    mode.add_argument("--snapshot", metavar="OUT_JSON")
    mode.add_argument("--check", metavar="SNAPSHOT_JSON")
    mode.add_argument("--disk-floor", action="store_true")
    mode.add_argument("--self-test", nargs="?", const="", default=None, metavar="SCRATCH_DIR")
    mode.add_argument("--self-test-override", nargs="?", const="", default=None, metavar="SCRATCH_DIR")
    mode.add_argument("--self-test-sweep", nargs="?", const="", default=None, metavar="SCRATCH_DIR")

    p.add_argument("--require-all", action="store_true")
    p.add_argument("--runner-caches", action="store_true", help="with --disk-floor, first bound the tool's Metal cache and old archive scratch: only on a Mac whose account runs jobs and builds alone")
    p.add_argument("--floor-gib", type=float, default=float(DEFAULT_DISK_FLOOR_GIB))
    p.add_argument("--darwin-cache-dir", default=None)
    p.add_argument("--user-cache-dir", default=None)
    p.add_argument("--native-work-dir", default=None)
    p.add_argument("--unvalidated-cap-mib", type=float, default=None)
    p.add_argument("--unvalidated-warm-mib", type=float, default=None)
    p.add_argument("--validated-cap-mib", type=float, default=None)
    p.add_argument("--validated-warm-mib", type=float, default=None)
    p.add_argument("--aggregate-cap-mib", type=float, default=None)
    p.add_argument("--aggregate-headroom-mib", type=float, default=None)
    p.add_argument("--job-root", action="append", default=[], metavar="DIR", help="a folder the job's processes run from or use as their temp folder (its checkout, its lane's temp folder); repeatable, none: every folder made during the job counts")
    p.add_argument("--native-max-age-days", type=float, default=DEFAULT_NATIVE_MAX_AGE_DAYS)
    return p


def main(argv: list[str]) -> int:
    args = build_parser().parse_args(argv[1:])

    if args.self_test is not None:
        return self_test(args.self_test or None, run_override=True, run_sweep=True)
    if args.self_test_override is not None:
        return self_test(args.self_test_override or None, run_override=True, run_sweep=False)
    if args.self_test_sweep is not None:
        return self_test(args.self_test_sweep or None, run_override=False, run_sweep=True)

    if args.check_scratch_home:
        root = pathlib.Path(args.check_scratch_home).resolve()
        findings = check_scratch_home(root)
        for line in findings:
            print(line)
        if findings:
            return 1
        print("check_test_caches --check-scratch-home: ok")
        return 0

    if args.check_binaries:
        build_dir = pathlib.Path(args.check_binaries).resolve()
        findings, counts = check_binaries(build_dir, require_all=args.require_all)
        for line in findings:
            print(line)
        if findings:
            return 1
        total = sum(counts.values())
        print(
            f"check_test_caches --check-binaries: ok ({total} binaries: "
            f"{counts['tool']} tool, {counts['player']} player, {counts['test']} test)"
        )
        return 0

    darwin_dir = pathlib.Path(args.darwin_cache_dir).resolve() if args.darwin_cache_dir else default_darwin_cache_dir()
    unval_cap_mib = args.unvalidated_cap_mib if args.unvalidated_cap_mib is not None else float(DEFAULT_UNVALIDATED_CAP_MIB)
    unval_warm_mib = args.unvalidated_warm_mib if args.unvalidated_warm_mib is not None else (
        float(DEFAULT_UNVALIDATED_WARM_MIB) if args.unvalidated_cap_mib is None else unval_cap_mib / 2.0
    )
    val_cap_mib = args.validated_cap_mib if args.validated_cap_mib is not None else float(DEFAULT_VALIDATED_CAP_MIB)
    val_warm_mib = args.validated_warm_mib if args.validated_warm_mib is not None else (
        float(DEFAULT_VALIDATED_WARM_MIB) if args.validated_cap_mib is None else val_cap_mib / 2.0
    )
    agg_cap_mib = args.aggregate_cap_mib if args.aggregate_cap_mib is not None else float(DEFAULT_AGGREGATE_CAP_MIB)
    agg_headroom_mib = args.aggregate_headroom_mib if args.aggregate_headroom_mib is not None else (
        float(DEFAULT_AGGREGATE_HEADROOM_MIB) if args.aggregate_cap_mib is None else min(val_warm_mib, agg_cap_mib / 2.0)
    )
    unval_bytes = int(unval_cap_mib * 1024 * 1024)
    unval_warm_bytes = int(unval_warm_mib * 1024 * 1024)
    val_bytes = int(val_cap_mib * 1024 * 1024)
    val_warm_bytes = int(val_warm_mib * 1024 * 1024)
    agg_bytes = int(agg_cap_mib * 1024 * 1024)
    agg_headroom_bytes = int(agg_headroom_mib * 1024 * 1024)

    if args.disk_floor:
        if args.runner_caches and fcntl is not None and darwin_dir is not None and darwin_dir.is_dir():
            sweep_runner_caches(darwin_dir, time.time())
        findings, info = check_disk_floor(darwin_dir, int(args.floor_gib * 1024 ** 3))
        for line in findings:
            print(line)
        if findings:
            return 1
        print(f"check_test_caches --disk-floor: ok ({info['free_bytes'] / 1024 ** 3:.1f} GiB free, floor {args.floor_gib:.0f} GiB)")  # type: ignore[operator]
        return 0

    if args.sweep:
        if fcntl is None:
            print("check_test_caches --sweep: skipped (flock unavailable on this platform)")
            return 0
        user_dir = pathlib.Path(args.user_cache_dir).resolve() if args.user_cache_dir else default_user_cache_dir()
        native_work = pathlib.Path(args.native_work_dir).resolve() if args.native_work_dir else default_native_work_dir()
        res = sweep_caches(
            darwin_cache_dir=darwin_dir,
            user_cache_dir=user_dir,
            native_work_dir=native_work,
            unvalidated_cap_bytes=unval_bytes,
            validated_cap_bytes=val_bytes,
            aggregate_cap_bytes=agg_bytes,
            native_max_age_days=args.native_max_age_days,
            unvalidated_warm_bytes=unval_warm_bytes,
            validated_warm_bytes=val_warm_bytes,
            aggregate_headroom_bytes=agg_headroom_bytes,
        )
        for w in res["warnings"]:  # type: ignore[union-attr]
            print(w)
        native_stats = res["native"]
        print(
            "check_test_caches --sweep: ok "
            f"(gpuarchiver_removed={res['gpuarchiver_removed']} overflow_removed={res['overflow_removed']} "
            f"classes_reset={res['classes_reset']} aggregate_evicted={res['aggregate_evicted']} "
            f"locked_skipped={res['locked_skipped']} game_folders={res['game_folders']} native_removed={native_stats['removed_entries']} "  # type: ignore[index]
            f"native_locks_removed={native_stats['removed_locks']} warnings={len(res['warnings'])})"  # type: ignore[index,arg-type]
        )
        return 0

    if args.snapshot:
        out = pathlib.Path(args.snapshot).resolve()
        out.parent.mkdir(parents=True, exist_ok=True)
        snap = take_snapshot(darwin_dir)
        out.write_text(json.dumps(snap, indent=2) + "\n", encoding="utf-8")
        print(f"check_test_caches --snapshot: wrote {out} ({len(snap['tests'])} test folders)")  # type: ignore[arg-type]
        return 0

    if args.check:
        snap_path = pathlib.Path(args.check).resolve()
        job_roots = [pathlib.Path(r) for r in args.job_root] or None
        findings, info = check_against_snapshot(
            snap_path,
            darwin_dir,
            unval_bytes,
            val_bytes,
            agg_bytes,
            unvalidated_warm_bytes=unval_warm_bytes,
            validated_warm_bytes=val_warm_bytes,
            trim=True,
            job_roots=job_roots,
        )
        for line in info.get("growth_lines", []):  # type: ignore[union-attr]
            print(line)
        for line in info.get("warnings", []):  # type: ignore[union-attr]
            print(line)
        for line in findings:
            print(line)
        if findings:
            return 1
        agg_mib = info.get("aggregate_bytes", 0) / (1024.0 * 1024.0)  # type: ignore[operator]
        print(f"check_test_caches --check: ok (gpuarchiver=0, test_metal_aggregate={agg_mib:.2f} MiB)")
        return 0

    return 2


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
