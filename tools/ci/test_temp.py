#!/usr/bin/env python3
"""Scoped temporary directories for Python test scripts (manual 01).

Creates jage-t-<pid>-<seq>-<tag> under the process temp root, removes it on exit
(clearing read-only attributes and retrying up to 5 s on Windows), sweeps dead
processes' jage-t-<pid>-* folders once per process (skipping jage-t-cmake-* and
.jage-keep), and honours JAGE_KEEP_TEST_TEMP=1. Works under python3 -I.
"""

from __future__ import annotations

import contextlib
import ctypes
import errno
import os
import re
import shutil
import stat
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Iterator

_PREFIX = "jage-t-"
_CMAKE_PREFIX = "jage-t-cmake-"
_KEEP_SENTINEL = ".jage-keep"
_WINDOWS_RETRY_BUDGET_S = 5.0
_LOCK = threading.Lock()
_SEQ = 0
_SWEPT_ROOTS: set[str] = set()
_OWNER_RE = re.compile(r"^jage-t-([0-9]+)-")


def _keep_enabled() -> bool:
    return os.environ.get("JAGE_KEEP_TEST_TEMP") == "1"


def _temp_root() -> Path:
    order = ("TMP", "TEMP", "TMPDIR") if os.name == "nt" else ("TMPDIR", "TEMP", "TMP")
    for key in order:
        val = os.environ.get(key)
        if val:
            return Path(val)
    return Path(tempfile.gettempdir())


def _sanitize_tag(tag: str) -> str:
    clean = re.sub(r"[^A-Za-z0-9._-]+", "-", tag).strip("-")
    return clean or "temp"


_WIN32_KERNEL32 = None


def _win32_kernel32():
    global _WIN32_KERNEL32
    if _WIN32_KERNEL32 is None:
        from ctypes import wintypes

        dll = ctypes.WinDLL("kernel32", use_last_error=True)
        dll.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        dll.OpenProcess.restype = wintypes.HANDLE
        dll.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
        dll.GetExitCodeProcess.restype = wintypes.BOOL
        dll.CloseHandle.argtypes = [wintypes.HANDLE]
        dll.CloseHandle.restype = wintypes.BOOL
        _WIN32_KERNEL32 = dll
    return _WIN32_KERNEL32


def process_alive(pid: int) -> bool:
    """Return True if pid appears alive; False if certain dead.

    Uses Win32 OpenProcess + GetExitCodeProcess on Windows (never os.kill, where
    signal 0 is CTRL_C_EVENT) and os.kill(pid, 0) on POSIX. On Linux a zombie has
    ended: a container whose first process never reaps keeps orphans as zombies.
    """
    if pid <= 0:
        return False
    if os.name == "nt":
        from ctypes import wintypes

        PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
        STILL_ACTIVE = 259
        kernel32 = _win32_kernel32()
        handle = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, int(pid))
        if not handle:
            err = ctypes.get_last_error()
            return err == 5  # ERROR_ACCESS_DENIED: process exists
        try:
            code = wintypes.DWORD(0)
            if not kernel32.GetExitCodeProcess(handle, ctypes.byref(code)):
                return False
            return code.value == STILL_ACTIVE
        finally:
            kernel32.CloseHandle(handle)
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return not _zombie(pid)
    except OSError as exc:
        return exc.errno != errno.ESRCH
    return not _zombie(pid)


def _zombie(pid: int) -> bool:
    """True when /proc names pid a zombie (state Z): it ended and waits for a parent to reap it."""
    try:
        with open(f"/proc/{pid}/stat", "rb") as f:
            stat_line = f.read()
    except OSError:
        return False
    # the state follows the command name, which is in parentheses and may itself hold ") "
    end = stat_line.rfind(b")")
    return end >= 0 and stat_line[end + 2:end + 3] == b"Z"


def _clear_readonly(path: str) -> None:
    try:
        mode = os.lstat(path).st_mode
        if stat.S_ISLNK(mode):
            return
        if stat.S_ISDIR(mode):
            os.chmod(path, mode | stat.S_IRUSR | stat.S_IWUSR | stat.S_IXUSR)
        else:
            os.chmod(path, mode | stat.S_IRUSR | stat.S_IWUSR)
    except OSError:
        pass


def _make_tree_writable(root: Path) -> None:
    _clear_readonly(str(root))
    for dirpath, dirnames, filenames in os.walk(root, topdown=True, followlinks=False):
        _clear_readonly(dirpath)
        for name in dirnames:
            _clear_readonly(os.path.join(dirpath, name))
        for name in filenames:
            _clear_readonly(os.path.join(dirpath, name))


def remove_tree(path: Path, retry: bool = True) -> bool:
    """Remove a file or directory tree, clearing read-only attributes and retrying on Windows."""
    if not path.exists() and not path.is_symlink():
        return True

    def _on_error(func, target, exc):
        if isinstance(exc[1] if isinstance(exc, tuple) else exc, FileNotFoundError):
            return  # another process's sweep took it
        _clear_readonly(target)
        parent = os.path.dirname(target)
        if parent:
            _clear_readonly(parent)
        if func not in (os.unlink, os.remove, os.rmdir):
            return  # rmtree opens and lists folders with more than the path
        try:
            func(target)
        except FileNotFoundError:
            pass

    def _attempt() -> bool:
        if not path.exists() and not path.is_symlink():
            return True
        try:
            if path.is_symlink() or path.is_file():
                _clear_readonly(str(path))
                path.unlink(missing_ok=True)
                return True
            _make_tree_writable(path)
            if sys.version_info >= (3, 12):
                shutil.rmtree(path, onexc=_on_error)
            else:
                shutil.rmtree(path, onerror=_on_error)
        except FileNotFoundError:
            return True
        except OSError:
            pass
        return not path.exists() and not path.is_symlink()

    if _attempt() or not retry:
        return not path.exists() and not path.is_symlink()
    if os.name == "nt":
        deadline = time.monotonic() + _WINDOWS_RETRY_BUDGET_S
        delay = 0.01
        while time.monotonic() < deadline:
            time.sleep(delay)
            if _attempt():
                return True
            delay = min(delay * 2.0, 0.25)
    return not path.exists() and not path.is_symlink()



def sweep_dead_temp_dirs(root: Path | None = None) -> None:
    """Remove dead processes' jage-t-<pid>-* folders, skipping jage-t-cmake-* and .jage-keep."""
    base = _temp_root() if root is None else Path(root)
    if not base.is_dir():
        return
    self_pid = os.getpid()
    try:
        entries = list(base.iterdir())
    except OSError:
        return
    for entry in entries:
        name = entry.name
        if not name.startswith(_PREFIX) or name.startswith(_CMAKE_PREFIX):
            continue
        match = _OWNER_RE.match(name)
        if not match:
            continue
        owner = int(match.group(1))
        if owner == self_pid or process_alive(owner):
            continue
        try:
            if not entry.is_dir() or entry.is_symlink():
                continue
            if (entry / _KEEP_SENTINEL).exists():
                continue
        except OSError:
            continue
        remove_tree(entry, retry=False)


def _sweep_once(root: Path) -> None:
    key = str(root)
    with _LOCK:
        if key in _SWEPT_ROOTS:
            return
        _SWEPT_ROOTS.add(key)
    sweep_dead_temp_dirs(root)


@contextlib.contextmanager
def temp_dir(tag: str) -> Iterator[Path]:
    """Create a scoped temp directory and remove it on every exit."""
    global _SEQ
    root = _temp_root()
    if not _keep_enabled():
        _sweep_once(root)
    with _LOCK:
        seq = _SEQ
        _SEQ += 1
    path = root / f"{_PREFIX}{os.getpid()}-{seq}-{_sanitize_tag(tag)}"
    path.mkdir(parents=True, exist_ok=True)
    try:
        yield path
    finally:
        if _keep_enabled():
            if path.is_dir():
                try:
                    (path / _KEEP_SENTINEL).write_text("kept by JAGE_KEEP_TEST_TEMP=1\n", encoding="utf-8")
                except OSError:
                    pass
                print(f"kept temp dir: {path}", flush=True)
        elif not remove_tree(path):
            print(f"warning: could not remove temp dir: {path}", file=sys.stderr, flush=True)
