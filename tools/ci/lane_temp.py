#!/usr/bin/env python3
"""The one place a CI lane's fresh test temp folder is made (manual 01, "Temp folders").

The folder is <root>/t<run id>-<tag>: the root is JAGE_TEST_TEMP_ROOT when set (a repository variable the macOS jobs pass), else
RUNNER_TEMP, else the checkout's parent; --gui puts a root under /Volumes/ on /private/tmp, which the console session's LaunchAgent
reaches. A tag longer than six characters becomes its first three and three hex digits of its hash.

A CoreCLR process puts its diagnostics socket into the temp folder, and the socket's path is cut at the socket address's size
(sockaddr_un::sun_path: 103 characters and the terminator on macOS, 107 on Linux). A cut name carries no process id and is shared
by every runtime in the folder, so the lane fails here, naming the folder, when the folder, the deepest test folder a runtime is
handed and the longest socket name together pass that size.

A cancelled run leaves its folder, so before the helper makes its own it sweeps the root. Beside every folder it makes, the helper
writes a marker file .<folder name>.lane under the root (not inside the folder, which is the tests' TMPDIR and must end empty). The
sweep removes a direct child of the root that is a real folder of this user, is named as the helper names folders
(t<digits>-<one to six lowercase letters or digits>), has its marker beside it, is not the folder this call hands out and whose own
modification time is more than 24 hours old; the marker goes with it, and so does a marker over 24 hours old that has no folder.
The age is the entry's own modification time and nothing inside it is read: a lane changes the entries of its folder all the
time, and no lane runs for a day. A link is never removed or entered. An entry that vanishes while the sweep looks at it or
removes it is passed over, an entry that cannot be removed is printed, and neither fails the lane. The sweep, the emptying of the
lane's own folder and its making run under a lock on the file .lane_temp.lock of the root, so no call removes by path what another
call has just made. The lock is tried for 30 seconds; a call without it (the time is over, or the lock file is no regular file of
this user) sweeps nothing and still makes its folder.

The root may be shared with other users (the GUI lane's /private/tmp), so nothing is opened, written or removed by a name alone:
an entry is taken only as what it must be, a regular file or a real folder of this user. A folder, and a marker that exists, is
looked at with lstat before anything is opened; the lock file is opened without following a link or waiting and judged by fstat,
and a new marker is made only where no entry of its name lies. The lane's own folder as anything else (a link, a file, a FIFO, another user's folder) fails the lane by name with nothing opened or
removed; a marker or a lock file as anything else means no marker or no lock, and the lane goes on. No open follows a link or
waits on a FIFO.

Usage: lane_temp.py --tag <part> [--gui]   prints the folder, made empty (the sweep's count goes to stderr)
       lane_temp.py --self-test
"""
from __future__ import annotations

import argparse
import contextlib
import hashlib
import io
import os
import re
import shutil
import signal
import stat
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_temp  # noqa: E402

# the path a socket address holds, without its terminator
SOCKET_PATH_LIMIT = {"darwin": 103, "linux": 107}
# dotnet-diagnostic-<pid>-<key>-socket at its longest: macOS pids reach 99998 and the key is the start time in seconds (10 digits);
# Linux pids reach 4194304 and the key is the start time in clock ticks since boot (11 digits: 31 years at 100 Hz)
LONGEST_SOCKET_NAME = {"darwin": len("dotnet-diagnostic-99998-1234567890-socket"), "linux": len("dotnet-diagnostic-4194304-12345678901-socket")}
# the deepest folder a test hands a runtime that may end without its shutdown: player.quit's hang case "qh" (cmake/JageTestTemp.cmake)
LONGEST_TEST_FOLDER = "jage-t-cmake-0123abcd-99-qh"
MAX_TAG = 6
# the helper's own folder names, whole
OWN_FORM = re.compile(r"\At[0-9]+-[a-z0-9]{1,6}\Z")
OWN_MARKER = re.compile(r"\A\.(t[0-9]+-[a-z0-9]{1,6})\.lane\Z")
SWEEP_AGE_S = 24 * 3600
LOCK_NAME = ".lane_temp.lock"
LOCK_WAIT_S = 30.0
# the self-test's stand-in for another process: called with a path right before the helper removes it
_before_remove = None


def short_tag(tag: str) -> str:
    safe = re.sub(r"[^A-Za-z0-9]", "", tag).lower() or "lane"
    if len(safe) <= MAX_TAG:
        return safe
    return safe[:3] + hashlib.sha1(tag.encode("utf-8")).hexdigest()[:3]


def lane_root(env: dict[str, str], gui: bool) -> str:
    root = env.get("JAGE_TEST_TEMP_ROOT", "") or env.get("RUNNER_TEMP", "")
    if not root:
        root = os.path.dirname(os.path.abspath(env.get("GITHUB_WORKSPACE", "") or os.getcwd()))
    if gui and root.startswith("/Volumes/"):
        root = "/private/tmp"
    return root.rstrip("/") or "/"


def lane_folder(env: dict[str, str], tag: str, gui: bool) -> str:
    run = env.get("GITHUB_RUN_ID", "") or str(os.getpid())
    return lane_root(env, gui).rstrip("/") + "/t" + run + "-" + short_tag(tag)


def budget(folder: str, platform: str) -> tuple[int, int]:
    """(the characters the deepest socket path takes, the platform's limit)."""
    limit = SOCKET_PATH_LIMIT.get(platform, SOCKET_PATH_LIMIT["darwin"])
    name = LONGEST_SOCKET_NAME.get(platform, LONGEST_SOCKET_NAME["linux"])
    return len(folder) + 1 + len(LONGEST_TEST_FOLDER) + 1 + name, limit


def over_budget(folder: str, platform: str) -> str:
    used, limit = budget(folder, platform)
    if used <= limit:
        return ""
    name = LONGEST_SOCKET_NAME.get(platform, LONGEST_SOCKET_NAME["linux"])
    return (f"the lane's test temp folder {folder} ({len(folder)} characters) with the deepest test folder {LONGEST_TEST_FOLDER} "
            f"({len(LONGEST_TEST_FOLDER)}) and the longest diagnostics socket name ({name}) takes {used} characters, over the "
            f"{limit} a socket path holds on {platform}: set the repository variable JAGE_TEST_TEMP_ROOT to a shorter folder")


def relative_root(env: dict[str, str], gui: bool) -> str:
    """The complaint about a root that is no absolute path: its length would not be the real path's."""
    root = lane_root(env, gui)
    if root.startswith("/"):
        return ""
    return f"the root of the lane's test temp folder, {root}, is not an absolute path: set JAGE_TEST_TEMP_ROOT to a folder that starts with /"


def marker_of(folder: str) -> str:
    return os.path.join(os.path.dirname(folder), "." + os.path.basename(folder) + ".lane")


def _remove_tree(path: str) -> list[str]:
    """Removes a folder with what it holds, by handle and without following a link; what is already gone is no problem."""
    problems: list[str] = []
    if _before_remove is not None:
        _before_remove(path)

    def note(error: BaseException, where: str) -> None:
        if not isinstance(error, FileNotFoundError):
            problems.append(f"{where}: {error}")

    if sys.version_info >= (3, 12):
        shutil.rmtree(path, onexc=lambda _f, where, error: note(error, str(where)))
    else:
        shutil.rmtree(path, onerror=lambda _f, where, info: note(info[1], str(where)))
    return problems


def _own(path: str, kind) -> os.stat_result | None:
    """The entry's own status when it is there, of the kind asked for and this user's."""
    try:
        info = os.lstat(path)
    except OSError:
        return None
    return info if kind(info.st_mode) and info.st_uid == os.getuid() else None


def sweep(root: str, now: float, keep: str = "", names: list[str] | None = None) -> tuple[list[str], list[str], list[str]]:
    """Removes the helper's own marked folders directly under the root whose own modification time is over 24 hours old, and old
    markers without a folder; never the folder named keep: (folders removed, markers removed, not removed)."""
    removed: list[str] = []
    markers: list[str] = []
    failed: list[str] = []
    if names is None:
        try:
            names = os.listdir(root)
        except OSError:
            return removed, markers, failed
    for name in sorted(names):
        path = os.path.join(root, name)
        orphan = OWN_MARKER.match(name)
        if orphan:
            info = _own(path, stat.S_ISREG)
            if info is None or orphan.group(1) == keep or now - info.st_mtime <= SWEEP_AGE_S or os.path.lexists(os.path.join(root, orphan.group(1))):
                continue
            try:
                os.unlink(path)
                markers.append(name)
            except FileNotFoundError:
                pass
            except OSError as error:
                failed.append(f"{path}: {error}")
            continue
        if not OWN_FORM.match(name) or name == keep:
            continue
        # a real folder of this user with the helper's marker beside it: a link, a file or a hand-made folder of that name stays
        info = _own(path, stat.S_ISDIR)
        if info is None or now - info.st_mtime <= SWEEP_AGE_S or _own(marker_of(path), stat.S_ISREG) is None:
            continue
        try:
            problems = _remove_tree(path)
        except OSError as error:
            problems = [f"{path}: {error}"]
        if problems:
            failed.extend(problems)
            continue
        removed.append(name)
        try:
            os.unlink(marker_of(path))
        except OSError:
            pass
    return removed, markers, failed


def _kind(mode: int) -> str:
    kinds = ((stat.S_ISLNK, "link"), (stat.S_ISDIR, "folder"), (stat.S_ISREG, "file"), (stat.S_ISFIFO, "FIFO"), (stat.S_ISSOCK, "socket"))
    return next((k for test, k in kinds if test(mode)), "device")


def _is_own(info: os.stat_result, kind) -> bool:
    return bool(kind(info.st_mode)) and info.st_uid == os.getuid()


@contextlib.contextmanager
def root_lock(root: str):
    """One helper call at a time per root: yields whether this call has the lock. The lock file is taken only as a regular file of
    this user, opened without following a link or waiting, and the lock is tried for LOCK_WAIT_S seconds; else nothing is locked."""
    import fcntl
    handle = -1
    why = ""
    try:
        os.makedirs(root, exist_ok=True)
        handle = os.open(os.path.join(root, LOCK_NAME), os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_NONBLOCK, 0o600)
        info = os.fstat(handle)
        if not _is_own(info, stat.S_ISREG):
            why = f"the lock file is a {_kind(info.st_mode)} of user {info.st_uid}"
        else:
            deadline = time.monotonic() + LOCK_WAIT_S
            while True:
                try:
                    fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    break
                except BlockingIOError:
                    if time.monotonic() >= deadline:
                        why = f"another call held it for {LOCK_WAIT_S:g} seconds"
                        break
                    time.sleep(0.2)
    except OSError as error:
        why = str(error)
    if why:
        print(f"lane_temp: no lock on {root} ({why}), nothing is swept", file=sys.stderr)
        if handle >= 0:
            os.close(handle)
        handle = -1
    try:
        yield handle >= 0
    finally:
        if handle >= 0:
            os.close(handle)


def write_marker(path: str) -> str:
    """Makes the marker as a new regular file, or takes one that is a regular file of this user already; else says why there is none."""
    flags = os.O_WRONLY | os.O_NOFOLLOW | os.O_NONBLOCK
    try:
        try:
            handle = os.open(path, flags | os.O_CREAT | os.O_EXCL, 0o600)
        except FileExistsError:
            before = os.lstat(path)
            if not _is_own(before, stat.S_ISREG):
                return f"a {_kind(before.st_mode)} of user {before.st_uid} lies at {path}"
            handle = os.open(path, flags)
            try:
                info = os.fstat(handle)
                if not _is_own(info, stat.S_ISREG) or (info.st_ino, info.st_dev) != (before.st_ino, before.st_dev):
                    return f"the entry at {path} changed while it was opened"
                if os.utime in os.supports_fd:
                    os.utime(handle)
            finally:
                os.close(handle)
            return ""
        try:
            os.write(handle, b"made by tools/ci/lane_temp.py\n")
        finally:
            os.close(handle)
    except OSError as error:
        return str(error)
    return ""


def hand_out(folder: str, now: float) -> int:
    """Sweeps the root, makes the folder empty with its marker and prints it: the folder alone on stdout."""
    root = os.path.dirname(folder)
    with root_lock(root) as locked:
        if locked:
            removed, markers, failed = sweep(root, now, os.path.basename(folder))
            print(f"lane_temp: removed {len(removed)} lane folder(s) and {len(markers)} marker(s) older than 24 hours from {root}"
                  + "".join(" " + n for n in removed), file=sys.stderr)
            for line in failed:
                print("lane_temp: not removed " + line, file=sys.stderr)
        problems: list[str] = []
        try:
            try:
                before = os.lstat(folder)
            except FileNotFoundError:
                before = None
            if before is not None and not _is_own(before, stat.S_ISDIR):
                # not ours to open or remove
                problems = [f"a {_kind(before.st_mode)} of user {before.st_uid} lies at that name; nothing was opened or removed"]
            else:
                if before is not None:
                    # the lane's own folder of an earlier attempt, whatever its age; gone already is as good
                    problems = _remove_tree(folder)
                if not problems:
                    os.mkdir(folder, 0o700)
                    if _own(folder, stat.S_ISDIR) is None or os.listdir(folder):
                        problems = ["not there as an empty folder of this user after it was made"]
        except OSError as error:
            problems = [str(error)]
        if problems:
            print("FAIL the lane's test temp folder " + folder + " could not be made empty: " + "; ".join(problems), file=sys.stderr)
            return 1
        problem = write_marker(marker_of(folder))
        if problem:
            print(f"lane_temp: no marker for {folder} ({problem}), no sweep will take it", file=sys.stderr)
    print(folder)
    return 0


def make(tag: str, gui: bool) -> int:
    problem = relative_root(dict(os.environ), gui)
    if problem:
        print("FAIL " + problem, file=sys.stderr)
        return 1
    folder = lane_folder(dict(os.environ), tag, gui)
    platform = "darwin" if sys.platform == "darwin" else "linux"
    problem = over_budget(folder, platform)
    if problem:
        print("FAIL " + problem, file=sys.stderr)
        return 1
    return hand_out(folder, time.time())


def self_test() -> int:
    if os.name == "nt":
        print("lane_temp self-test: ok (a Windows lane takes no socket path and tools/ci/windows-guest.sh keeps its own folder; nothing to check)")
        return 0
    failures: list[str] = []

    def check(cond: bool, what: str) -> None:
        if not cond:
            failures.append(what)
            print("FAIL " + what)

    env = {"JAGE_TEST_TEMP_ROOT": "/Volumes/CI/t", "RUNNER_TEMP": "/long/runner/temp", "GITHUB_RUN_ID": "15324"}
    check(lane_folder(env, "rest", False) == "/Volumes/CI/t/t15324-rest", f"the variable is the root ({lane_folder(env, 'rest', False)})")
    check(lane_folder({"RUNNER_TEMP": "/r/tmp/", "GITHUB_RUN_ID": "7"}, "rest", False) == "/r/tmp/t7-rest", "RUNNER_TEMP without the variable")
    check(lane_folder({"GITHUB_WORKSPACE": "/w/checkout", "GITHUB_RUN_ID": "7"}, "rest", False) == "/w/t7-rest", "the checkout's parent last")
    check(lane_folder(env, "gui", True) == "/private/tmp/t15324-gui", "a GUI lane under /Volumes/ goes to /private/tmp")
    check(lane_folder({"RUNNER_TEMP": "/r", "GITHUB_RUN_ID": "7"}, "gui", True) == "/r/t7-gui", "a GUI lane elsewhere keeps its root")
    problem = relative_root({"JAGE_TEST_TEMP_ROOT": "t", "RUNNER_TEMP": "/r"}, False)
    check(problem.startswith("the root of the lane's test temp folder, t, is not an absolute path"), f"a relative root is refused by name ({problem})")
    check(relative_root(env, False) == "" and relative_root({"GITHUB_WORKSPACE": "w/checkout"}, False) == "", "an absolute root and the checkout's parent pass")
    long_tag = short_tag("renderer")
    check(len(long_tag) == 6 and long_tag.startswith("ren") and long_tag == short_tag("renderer") and long_tag != short_tag("rendering"),
          f"a long tag is cut to six characters, stable and distinct ({long_tag})")
    # the lanes that share a run id and a root: the push gate's parts, and the Mac night's jobs as tools/ci/nightly-test.sh tags them
    shared = ["rest", "renderer", "gui", "macos-noexcept-macos-noexcept", "asan-ubsan-macos-asan-ubsan", "tsan-core-macos-tsan", "tsan-renderer-macos-tsan"]
    check(len({short_tag(t) for t in shared}) == len(shared), f"the lanes of one run get a folder each ({[short_tag(t) for t in shared]})")
    # the runner's folder fits on both systems; the folder of the push gate of run 15324 did not
    for platform in ("darwin", "linux"):
        used, limit = budget("/Volumes/CI/t/t1532499-ren123", platform)
        check(used <= limit, f"a seven-digit run under the variable fits on {platform} ({used} of {limit})")
    old = "/Volumes/CI/forgejo-runner/work/caf70bb84e6621ee/tmp/jage-ci-test-temp-15324-1-rest"
    problem = over_budget(old, "darwin")
    check(problem.startswith("the lane's test temp folder " + old) and "JAGE_TEST_TEMP_ROOT" in problem, f"the old folder fails by name ({problem})")
    edge = "/" + "x" * 33
    check(over_budget(edge, "linux") == "" and over_budget(edge, "darwin") != "", "Linux holds four characters more than macOS")
    check(SOCKET_PATH_LIMIT == {"darwin": 103, "linux": 107}, "the limits are sun_path less its terminator")
    # the sweep: only the helper's own form with its marker, only a real folder, only after 24 hours by the folder's own modification time
    check(all(OWN_FORM.match(n) for n in ("t15324-rest", "t7-ren06a", "t1532499-gui")), "the helper's names match its own form")
    check(not any(OWN_FORM.match(n) for n in ("t-rest", "t15324", "t15324-renderer", "t15324-Rest", "xt15324-rest", "t15324-rest.bak", "t15324-rest\n", "tmp")),
          "names that are not whole in the helper's form do not match")
    check(marker_of("/r/t7-rest") == "/r/.t7-rest.lane" and OWN_MARKER.match(".t7-rest.lane") and not OWN_MARKER.match(".t7-rest.lane.bak"),
          "the marker lies beside the folder under the root")
    global _before_remove
    with test_temp.temp_dir("lane-sweep") as base:
        root = str(base / "root")
        now = time.time()
        old = now - SWEEP_AGE_S - 60
        young = now - SWEEP_AGE_S + 60

        def folder_at(name: str, when: float, marked: bool = True) -> str:
            path = os.path.join(root, name)
            os.makedirs(os.path.join(path, "inner"))
            with open(os.path.join(path, "inner", "file"), "w", encoding="utf-8") as f:
                f.write("x")
            if marked:
                file_at("." + name + ".lane", when)
            os.utime(path, (when, when))
            return path

        def file_at(name: str, when: float) -> None:
            with open(os.path.join(root, name), "w", encoding="utf-8") as f:
                f.write("x")
            os.utime(os.path.join(root, name), (when, when))

        os.makedirs(root)
        folder_at("t100-rest", old)
        folder_at("t101-rest", young)
        folder_at("t102-gui", old)
        folder_at("jage-other", old)
        folder_at("t103-renderer", old)
        folder_at("t2024-backup", old, marked=False)
        folder_at("t107-rest", old)
        file_at("t104-rest", old)
        file_at(".t104-rest.lane", old)
        file_at(".t300-rest.lane", old)
        file_at(".t301-rest.lane", young)
        target = str(base / "target")
        os.makedirs(target)
        with open(os.path.join(target, "kept"), "w", encoding="utf-8") as f:
            f.write("x")
        os.utime(target, (old, old))
        os.symlink(target, os.path.join(root, "t105-rest"))
        file_at(".t105-rest.lane", old)
        # a nested folder of the form is no direct child of the root
        folder_at("keep", young, marked=False)
        os.makedirs(os.path.join(root, "keep", "t106-rest"))
        os.utime(os.path.join(root, "keep", "t106-rest"), (old, old))
        os.utime(os.path.join(root, "keep"), (young, young))
        removed, markers, failed = sweep(root, now, "t107-rest")
        left = sorted(os.listdir(root))
        check(removed == ["t100-rest", "t102-gui"] and not failed, f"the two old marked folders of the helper's form go ({removed}, {failed})")
        check(markers == [".t300-rest.lane"], f"an old marker without a folder goes, a young one and one with its folder stay ({markers})")
        check(left == [".jage-other.lane", ".t101-rest.lane", ".t103-renderer.lane", ".t104-rest.lane", ".t105-rest.lane", ".t107-rest.lane", ".t301-rest.lane", "jage-other", "keep",
                       "t101-rest", "t103-renderer", "t104-rest", "t105-rest", "t107-rest", "t2024-backup"],
              f"a young folder, foreign names, a hand-made folder without a marker, the folder to keep, a file and a link of the form stay ({left})")
        check(os.path.islink(os.path.join(root, "t105-rest")) and os.path.isfile(os.path.join(target, "kept")), "a link of the form stays and its target is whole")
        check(os.path.isdir(os.path.join(root, "keep", "t106-rest")), "a folder of the form below a child of the root stays")
        check(sweep(os.path.join(root, "absent"), now) == ([], [], []), "a root that does not exist sweeps nothing")
        # an entry that vanishes: named by the listing and gone, and gone between the check and the removal
        check(sweep(root, now, "", ["t900-rest", ".t900-rest.lane", "t107-rest"]) == (["t107-rest"], [], []), "a listed entry that is gone is passed over")
        folder_at("t108-rest", old)
        _before_remove = shutil.rmtree
        try:
            gone = sweep(root, now)
        finally:
            _before_remove = None
        check(gone[2] == [] and not os.path.lexists(os.path.join(root, "t108-rest")), f"a folder another call removed first is no failure ({gone})")
        # a real call: an old folder swept, the lane's own young folder emptied, stdout the folder and nothing else
        folder_at("t109-gui", old)
        own = folder_at("t200-rest", young)
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = hand_out(own, now)
        check(rc == 0 and out.getvalue() == own + "\n", f"stdout carries the folder and nothing else ({rc}, {out.getvalue()!r})")
        check("removed 1 lane folder(s)" in err.getvalue() and "t109-gui" in err.getvalue(), f"the sweep's count goes to stderr ({err.getvalue()!r})")
        check(os.path.isdir(own) and os.listdir(own) == [] and os.path.isfile(marker_of(own)) and os.path.isdir(os.path.join(root, "t101-rest", "inner")),
              "the lane's own young folder is emptied and marked, another young folder is whole")
        # the own folder vanishing under the helper's hands still gives the folder
        folder_at("t201-rest", young, marked=False)
        _before_remove = shutil.rmtree
        try:
            with contextlib.redirect_stdout(io.StringIO()) as out, contextlib.redirect_stderr(io.StringIO()):
                rc = hand_out(os.path.join(root, "t201-rest"), now)
        finally:
            _before_remove = None
        check(rc == 0 and out.getvalue() == os.path.join(root, "t201-rest") + "\n" and os.listdir(os.path.join(root, "t201-rest")) == [],
              f"the lane's own folder gone before its emptying is made all the same ({rc})")

        # what another user could put at a name the helper uses: a link, a FIFO, a file, a folder; each call ends within seconds
        secret = str(base / "secret")
        with open(secret, "w", encoding="utf-8") as f:
            f.write("keep")
        secret_dir = str(base / "secret-dir")
        os.makedirs(secret_dir)
        with open(os.path.join(secret_dir, "kept"), "w", encoding="utf-8") as f:
            f.write("keep")

        def whole() -> bool:
            with open(secret, encoding="utf-8") as f:
                return f.read() == "keep" and os.path.isfile(os.path.join(secret_dir, "kept"))

        def place(path: str, what: str) -> None:
            if what == "link":
                os.symlink(secret, path)
            elif what == "folder link":
                os.symlink(secret_dir, path)
            elif what == "FIFO":
                os.mkfifo(path, 0o666)
            elif what == "file":
                with open(path, "w", encoding="utf-8") as f:
                    f.write("keep")
            elif what == "folder":
                os.makedirs(path)

        class Late(BaseException):
            """The alarm of a guarded call; no Exception, so nothing in the helper catches it."""

        alarms: list[str] = []

        def guarded(case: str, folder: str) -> tuple[int, str, str, float]:
            """A hand-out under an alarm of 5 seconds: (rc, stdout, stderr, seconds); a call the alarm ended has rc -1 and is in alarms."""
            out, err = io.StringIO(), io.StringIO()

            def late(_signal, _frame):
                alarms.append(case)
                raise Late()

            earlier = signal.signal(signal.SIGALRM, late)
            started = time.monotonic()
            signal.alarm(5)
            try:
                with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                    rc = hand_out(folder, now)
            except Late:
                rc = -1
            finally:
                signal.alarm(0)
                signal.signal(signal.SIGALRM, earlier)
            return rc, out.getvalue(), err.getvalue(), time.monotonic() - started

        def prompt(case: str, seconds: float) -> bool:
            return case not in alarms and seconds < 4.5

        def hostile(case: str, lock: str = "", marker: str = "", own: str = "") -> tuple[int, str, str, str, bool]:
            """A hand-out of t7-rest in a root of its own with an old marked folder t1-rest: (rc, stdout, stderr, the root, in time)."""
            nonlocal root
            root = str(base / case)
            os.makedirs(root)
            folder_at("t1-rest", old)
            place(os.path.join(root, LOCK_NAME), lock)
            place(os.path.join(root, ".t7-rest.lane"), marker)
            place(os.path.join(root, "t7-rest"), own)
            rc, text, err, seconds = guarded(case, os.path.join(root, "t7-rest"))
            return rc, text, err + f" [{seconds:.1f} s{', ended by the alarm' if case in alarms else ''}]", root, prompt(case, seconds)

        for what in ("link", "FIFO", "folder"):
            rc, text, err, at, in_time = hostile("marker-" + what.replace(" ", "-"), marker=what)
            check(in_time and rc == 0 and text == at + "/t7-rest\n" and "no marker for" in err and whole() and _kind(os.lstat(at + "/.t7-rest.lane").st_mode) == what,
                  f"a {what} at the marker's name: no marker, the lane goes on, nothing behind it touched ({rc}, {err!r})")
        rc, text, err, at, in_time = hostile("marker-file", marker="file")
        with open(at + "/.t7-rest.lane", encoding="utf-8") as f:
            check(in_time and rc == 0 and text == at + "/t7-rest\n" and "no marker" not in err and f.read() == "keep", f"an own file at the marker's name is the marker, not rewritten ({rc}, {err!r})")
        for what in ("link", "FIFO", "folder"):
            rc, text, err, at, in_time = hostile("lock-" + what, lock=what)
            check(in_time and rc == 0 and text == at + "/t7-rest\n" and "no lock on" in err and "removed" not in err and os.path.isdir(at + "/t1-rest/inner") and whole()
                  and os.path.isdir(at + "/t7-rest") and _kind(os.lstat(os.path.join(at, LOCK_NAME)).st_mode) == what,
                  f"a {what} at the lock's name: no lock, nothing swept, the folder made ({rc}, {err!r})")
        rc, text, err, at, in_time = hostile("lock-file", lock="file")
        check(in_time and rc == 0 and "removed 1 lane folder(s)" in err and not os.path.lexists(at + "/t1-rest"), f"an own file at the lock's name is the lock ({rc}, {err!r})")
        for what in ("link", "folder link", "FIFO", "file"):
            rc, text, err, at, in_time = hostile("own-" + what.replace(" ", "-"), own=what)
            kind = "link" if "link" in what else what
            check(in_time and rc == 1 and text == "" and f"a {kind} of user" in err and "nothing was opened or removed" in err and whole()
                  and _kind(os.lstat(at + "/t7-rest").st_mode) == kind and not os.path.lexists(at + "/.t7-rest.lane"),
                  f"a {what} at the lane folder's name fails the lane by name with nothing removed ({rc}, {text!r}, {err!r})")
        # a lock another call holds past the bound: nothing swept, the folder made
        global LOCK_WAIT_S
        import fcntl
        root = str(base / "lock-held")
        os.makedirs(root)
        held = os.open(os.path.join(root, LOCK_NAME), os.O_RDWR | os.O_CREAT, 0o600)
        fcntl.flock(held, fcntl.LOCK_EX)
        bound, LOCK_WAIT_S = LOCK_WAIT_S, 0.5
        try:
            folder_at("t1-rest", old)
            rc, text, err, waited = guarded("lock-held", os.path.join(root, "t7-rest"))
        finally:
            LOCK_WAIT_S = bound
            os.close(held)
        check(prompt("lock-held", waited) and rc == 0 and text == root + "/t7-rest\n" and "another call held it" in err and os.path.isdir(root + "/t1-rest/inner") and waited >= 0.4,
              f"a lock held past the bound: nothing swept, the folder made ({rc}, {waited:.1f} s{', ended by the alarm' if 'lock-held' in alarms else ''}, {err!r})")
        check(not alarms, f"no guarded call ran into its alarm ({alarms})")
        check(bound == 30.0, "the lock is tried for 30 seconds")
    if failures:
        return 1
    print("lane_temp self-test: ok")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--tag", help="the lane's part, made short")
    parser.add_argument("--gui", action="store_true", help="a root under /Volumes/ becomes /private/tmp")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.tag:
        parser.error("--tag is required")
    return make(args.tag, args.gui)


if __name__ == "__main__":
    sys.exit(main())
