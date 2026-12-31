#!/usr/bin/env python3
"""The one way a test script starts and ends the processes it owns (manual 01, "Temp folders").

Every child started with start_child runs in a process group of its own and is tied to the caller's lifetime:
- Normal cleanup (stop_children): a termination signal first to each child's process group so the player drains its zones and
  CoreCLR removes its clr-debug-pipe files and dotnet-diagnostic socket from the temp folder; what stays past the grace is killed
  with its group. On Windows the tree is ended with taskkill as before (its pipes are named pipes, nothing stays in the temp folder).
- Abrupt parent death (SIGKILL, TerminateProcess, timeout, cancelled job): on POSIX a per-child guardian in the child's session
  watches the caller's pipe and, on EOF, sends SIGTERM to the child's group followed by SIGKILL after parent_death_grace_s; on
  Windows every child joins a Win32 job object with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE.

Usage as a module: start_child(args, ...), stop_children(processes, grace_s). As a script: child_stop.py --self-test.
"""
from __future__ import annotations

import ctypes
import os
import select
import signal
import subprocess
import sys
import threading
import time
from collections.abc import Iterable, Sequence

STOP_GRACE_S = 30.0
PARENT_DEATH_GRACE_S = 3.0

_PIPE_LOCK = threading.Lock()
_PARENT_PIPE_READ: int | None = None
_PARENT_PIPE_WRITE: int | None = None

_WIN32_JOB_LOCK = threading.Lock()
_WIN32_JOB_HANDLE: int | None = None
_WIN32_KERNEL32 = None


def _write_pid_file(path: str, pid: int) -> None:
    tmp = f"{path}.{os.getpid()}.tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        f.write(f"{pid}\n")
    os.replace(tmp, path)


def _parent_death_read_fd() -> int:
    global _PARENT_PIPE_READ, _PARENT_PIPE_WRITE
    with _PIPE_LOCK:
        if _PARENT_PIPE_READ is None:
            r_fd, w_fd = os.pipe()
            os.set_inheritable(r_fd, False)
            os.set_inheritable(w_fd, False)
            _PARENT_PIPE_READ = r_fd
            _PARENT_PIPE_WRITE = w_fd
        return _PARENT_PIPE_READ


def _win32_job() -> int:
    global _WIN32_JOB_HANDLE, _WIN32_KERNEL32
    with _WIN32_JOB_LOCK:
        if _WIN32_JOB_HANDLE is not None:
            return _WIN32_JOB_HANDLE
        from ctypes import wintypes

        class _BasicLimitInfo(ctypes.Structure):
            _fields_ = [
                ("PerProcessUserTimeLimit", ctypes.c_int64),
                ("PerJobUserTimeLimit", ctypes.c_int64),
                ("LimitFlags", wintypes.DWORD),
                ("MinimumWorkingSetSize", ctypes.c_size_t),
                ("MaximumWorkingSetSize", ctypes.c_size_t),
                ("ActiveProcessLimit", wintypes.DWORD),
                ("Affinity", ctypes.c_size_t),
                ("PriorityClass", wintypes.DWORD),
                ("SchedulingClass", wintypes.DWORD),
            ]

        class _IoCounters(ctypes.Structure):
            _fields_ = [
                ("ReadOperationCount", ctypes.c_uint64),
                ("WriteOperationCount", ctypes.c_uint64),
                ("OtherOperationCount", ctypes.c_uint64),
                ("ReadTransferCount", ctypes.c_uint64),
                ("WriteTransferCount", ctypes.c_uint64),
                ("OtherTransferCount", ctypes.c_uint64),
            ]

        class _ExtendedLimitInfo(ctypes.Structure):
            _fields_ = [
                ("BasicLimitInformation", _BasicLimitInfo),
                ("IoInfo", _IoCounters),
                ("ProcessMemoryLimit", ctypes.c_size_t),
                ("JobMemoryLimit", ctypes.c_size_t),
                ("PeakProcessMemoryUsed", ctypes.c_size_t),
                ("PeakJobMemoryUsed", ctypes.c_size_t),
            ]

        dll = ctypes.WinDLL("kernel32", use_last_error=True)
        dll.CreateJobObjectW.argtypes = [wintypes.LPVOID, wintypes.LPCWSTR]
        dll.CreateJobObjectW.restype = wintypes.HANDLE
        dll.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, wintypes.LPVOID, wintypes.DWORD]
        dll.SetInformationJobObject.restype = wintypes.BOOL
        dll.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
        dll.AssignProcessToJobObject.restype = wintypes.BOOL
        dll.CloseHandle.argtypes = [wintypes.HANDLE]
        dll.CloseHandle.restype = wintypes.BOOL

        job = dll.CreateJobObjectW(None, None)
        if not job:
            raise OSError(ctypes.get_last_error(), "CreateJobObjectW failed")
        info = _ExtendedLimitInfo()
        info.BasicLimitInformation.LimitFlags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        if not dll.SetInformationJobObject(job, 9, ctypes.byref(info), ctypes.sizeof(info)):
            err = ctypes.get_last_error()
            dll.CloseHandle(job)
            raise OSError(err, "SetInformationJobObject failed")
        _WIN32_KERNEL32 = dll
        _WIN32_JOB_HANDLE = int(job)
        return _WIN32_JOB_HANDLE


def _assign_windows_job(p: subprocess.Popen) -> None:
    job = _win32_job()
    # _handle is the process handle CPython holds open until wait(); AssignProcessToJobObject may see ACCESS_DENIED if p already exited
    if not _WIN32_KERNEL32.AssignProcessToJobObject(job, int(p._handle)):
        if p.poll() is None:
            raise OSError(ctypes.get_last_error(), "AssignProcessToJobObject failed")


def start_child(
    args: Sequence[str],
    *,
    stdin=None,
    stdout=None,
    stderr=None,
    text: bool = False,
    env=None,
    cwd=None,
    parent_death_grace_s: float = PARENT_DEATH_GRACE_S,
    pid_file: str | None = None,
) -> subprocess.Popen:
    """Start a child process in its own group and ensure it ends if this parent dies abruptly."""
    if os.name == "nt":
        p = subprocess.Popen(
            args,
            stdin=stdin,
            stdout=stdout,
            stderr=stderr,
            text=text,
            env=env,
            cwd=cwd,
            creationflags=subprocess.CREATE_NEW_PROCESS_GROUP,
        )
        _assign_windows_job(p)
        if pid_file:
            _write_pid_file(pid_file, p.pid)
        return p
    r_fd = _parent_death_read_fd()
    guard_cmd = [
        sys.executable,
        "-X",
        "utf8",
        "-I",
        os.path.abspath(__file__),
        "--guard",
        str(r_fd),
        str(parent_death_grace_s),
        pid_file or "",
        "--",
        *args,
    ]
    return subprocess.Popen(
        guard_cmd,
        stdin=stdin,
        stdout=stdout,
        stderr=stderr,
        text=text,
        env=env,
        cwd=cwd,
        start_new_session=True,
        pass_fds=(r_fd,),
    )


def _run_guard(r_fd: int, grace_s: float, pid_file: str, cmd: list[str]) -> int:
    if not cmd:
        return 2
    # exit immediately without spawning if the parent already died before the guardian started
    readable, _, _ = select.select([r_fd], [], [], 0.0)
    if readable:
        try:
            if os.read(r_fd, 1) == b"":
                return 128 + signal.SIGTERM
        except OSError:
            return 128 + signal.SIGTERM

    group_signalled = False

    def _on_term(signum: int, frame) -> None:
        nonlocal group_signalled
        group_signalled = True

    # Python handlers (unlike SIG_IGN) reset to SIG_DFL across execve, so the child gets default signal handling
    signal.signal(signal.SIGTERM, _on_term)
    if hasattr(signal, "SIGHUP"):
        signal.signal(signal.SIGHUP, _on_term)
    if group_signalled:
        return 128 + signal.SIGTERM

    try:
        child = subprocess.Popen(cmd, close_fds=True)
    except OSError as exc:
        sys.stderr.write(f"child_stop: {cmd[0]}: {exc}\n")
        sys.stderr.flush()
        return 127
    if pid_file:
        _write_pid_file(pid_file, child.pid)
    if group_signalled:
        try:
            child.terminate()
        except OSError:
            pass

    child_done = threading.Event()
    parent_died = threading.Event()

    def _watch_parent() -> None:
        while True:
            try:
                chunk = os.read(r_fd, 1)
            except InterruptedError:
                continue
            except OSError:
                break
            if chunk == b"":
                break
        if child_done.is_set():
            return
        parent_died.set()
        try:
            os.killpg(os.getpid(), signal.SIGTERM)
        except OSError:
            pass
        if child_done.wait(timeout=max(0.1, grace_s)):
            return
        try:
            child.kill()
        except OSError:
            pass
        try:
            os.killpg(os.getpid(), signal.SIGKILL)
        except OSError:
            pass

    watcher = threading.Thread(target=_watch_parent, daemon=True)
    watcher.start()

    while True:
        try:
            rc = child.wait()
            break
        except InterruptedError:
            continue
    child_done.set()
    if parent_died.is_set():
        # end any lingering grandchild in the process group; the parent is already gone
        try:
            os.killpg(os.getpid(), signal.SIGKILL)
        except OSError:
            pass
        return 128 + signal.SIGTERM
    if rc < 0:
        sig = -rc
        try:
            signal.signal(sig, signal.SIG_DFL)
            os.kill(os.getpid(), sig)
        except OSError:
            return 128 + sig
    return rc


def _signal_group(p: subprocess.Popen, sig: int) -> None:
    try:
        os.killpg(p.pid, sig)
    except OSError:
        pass


def stop_children(processes: Iterable[subprocess.Popen], grace_s: float = STOP_GRACE_S) -> None:
    """Ends every process (each started in a session of its own) that still runs, and what its group started."""
    live = [p for p in processes if p.poll() is None]
    if os.name == "nt":
        for p in live:
            try:
                subprocess.run(["taskkill", "/T", "/F", "/PID", str(p.pid)], capture_output=True, timeout=30)
            except (OSError, subprocess.TimeoutExpired):
                pass
            try:
                p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                pass
        return
    for p in live:
        _signal_group(p, signal.SIGTERM)
    deadline = time.monotonic() + grace_s
    for p in live:
        try:
            p.wait(timeout=max(0.1, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            pass
    for p in live:
        _signal_group(p, signal.SIGKILL)  # the group's stragglers, and a leader the grace did not end
        try:
            p.wait(timeout=10)
        except subprocess.TimeoutExpired:
            pass


def _self_test() -> int:
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from test_temp import process_alive, temp_dir

    failures: list[str] = []
    if os.name != "nt":
        graceful = (
            "import signal, sys, time\n"
            "def end(n, f):\n"
            "    print(\x27ended cleanly\x27, flush=True)\n"
            "    sys.exit(0)\n"
            "signal.signal(signal.SIGTERM, end)\n"
            "print(\x27up\x27, flush=True)\n"
            "time.sleep(600)\n"
        )
        stubborn = "import signal, time\nsignal.signal(signal.SIGTERM, signal.SIG_IGN)\nprint(\x27up\x27, flush=True)\ntime.sleep(600)\n"
        kids = []
        for code in (graceful, stubborn):
            p = start_child([sys.executable, "-X", "utf8", "-I", "-c", code], stdout=subprocess.PIPE, text=True)
            if p.stdout is None or p.stdout.readline().strip() != "up":
                failures.append("a child did not start")
            kids.append(p)
        started = time.monotonic()
        stop_children(kids, grace_s=2.0)
        took = time.monotonic() - started
        out = kids[0].stdout.read() if kids[0].stdout is not None else ""
        if kids[0].returncode != 0 or "ended cleanly" not in out:
            failures.append(f"the child that handles SIGTERM ended with {kids[0].returncode} and printed {out!r}, not 0 and its clean end")
        if kids[1].returncode != -signal.SIGKILL:
            failures.append(f"the child that ignores SIGTERM ended with {kids[1].returncode}, not killed after the grace")
        for p in kids:
            if p.stdout is not None:
                p.stdout.close()
    else:
        took = 0.0

    # abrupt parent death: kill the parent process directly and check that graceful, stubborn and grandchild processes all exit
    with temp_dir("child-stop") as tmp:
        g_log = str(tmp / "graceful.log")
        g_pid_file = str(tmp / "graceful.pid")
        s_pid_file = str(tmp / "stubborn.pid")
        gc_pid_file = str(tmp / "grandchild.pid")
        parent_code = (
            "import os, subprocess, sys, time\n"
            f"sys.path.insert(0, {os.path.dirname(os.path.abspath(__file__))!r})\n"
            "from child_stop import start_child\n"
            f"g_log, g_pf, s_pf, gc_pf = {g_log!r}, {g_pid_file!r}, {s_pid_file!r}, {gc_pid_file!r}\n"
            "graceful = (\n"
            "    \x27import signal, sys, time\\n\x27\n"
            "    \x27def end(n, f):\\n\x27\n"
            "    \x27    open(sys.argv[1], \"w\").write(\"ended cleanly\\\\n\")\\n\x27\n"
            "    \x27    sys.exit(0)\\n\x27\n"
            "    \x27if hasattr(signal, \"SIGTERM\"): signal.signal(signal.SIGTERM, end)\\n\x27\n"
            "    \x27print(\"up\", flush=True)\\n\x27\n"
            "    \x27time.sleep(600)\\n\x27\n"
            ")\n"
            "stubborn = (\n"
            "    \x27import signal, subprocess, sys, time\\n\x27\n"
            "    \x27if hasattr(signal, \"SIGTERM\"): signal.signal(signal.SIGTERM, signal.SIG_IGN)\\n\x27\n"
            "    \x27gc = subprocess.Popen([sys.executable, \"-X\", \"utf8\", \"-I\", \"-c\", \"import time; time.sleep(600)\"])\\n\x27\n"
            "    \x27open(sys.argv[1], \"w\").write(str(gc.pid))\\n\x27\n"
            "    \x27print(\"up\", flush=True)\\n\x27\n"
            "    \x27time.sleep(600)\\n\x27\n"
            ")\n"
            "pg = start_child([sys.executable, \x27-X\x27, \x27utf8\x27, \x27-I\x27, \x27-c\x27, graceful, g_log], stdout=subprocess.PIPE, text=True, parent_death_grace_s=1.5, pid_file=g_pf)\n"
            "ps = start_child([sys.executable, \x27-X\x27, \x27utf8\x27, \x27-I\x27, \x27-c\x27, stubborn, gc_pf], stdout=subprocess.PIPE, text=True, parent_death_grace_s=1.5, pid_file=s_pf)\n"
            "assert pg.stdout.readline().strip() == \x27up\x27\n"
            "assert ps.stdout.readline().strip() == \x27up\x27\n"
            "g_pid = int(open(g_pf).read().strip())\n"
            "s_pid = int(open(s_pf).read().strip())\n"
            "gc_pid = int(open(gc_pf).read().strip())\n"
            "print(f\x27ready {g_pid} {s_pid} {gc_pid} {pg.pid} {ps.pid}\x27, flush=True)\n"
            "time.sleep(600)\n"
        )
        parent = subprocess.Popen(
            [sys.executable, "-X", "utf8", "-I", "-c", parent_code],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            start_new_session=os.name != "nt",
        )
        line = parent.stdout.readline().strip() if parent.stdout is not None else ""
        if not line.startswith("ready "):
            err = parent.stderr.read() if parent.stderr is not None else ""
            parent.kill()
            parent.wait(timeout=5)
            failures.append(f"parent-death fixture did not become ready ({line!r}): {err}")
            pids: list[int] = []
        else:
            pids = [int(tok) for tok in line.split()[1:]]
            g_pid, s_pid, gc_pid = pids[0], pids[1], pids[2]
            for pid in (g_pid, s_pid, gc_pid):
                if not process_alive(pid):
                    failures.append(f"child {pid} was not alive before parent kill")
            killed_at = time.monotonic()
            if os.name == "nt":
                parent.kill()
            else:
                os.kill(parent.pid, signal.SIGKILL)
            parent.wait(timeout=5)
            deadline = time.monotonic() + 8.0
            while time.monotonic() < deadline and any(process_alive(pid) for pid in pids):
                time.sleep(0.05)
            death_took = time.monotonic() - killed_at
            alive_after = [pid for pid in pids if process_alive(pid)]
            if alive_after:
                failures.append(f"processes {alive_after} outlived parent kill past 8 s")
                for pid in alive_after:
                    if os.name != "nt":
                        try:
                            os.kill(pid, signal.SIGKILL)
                        except OSError:
                            pass
            elif os.name != "nt":
                note = open(g_log, encoding="utf-8").read() if os.path.exists(g_log) else ""
                if "ended cleanly" not in note:
                    failures.append(f"graceful child did not run its SIGTERM handler on parent death ({note!r})")
        if parent.stdout is not None:
            parent.stdout.close()
        if parent.stderr is not None:
            parent.stderr.close()

    for f in failures:
        print("FAIL " + f)
    if failures:
        return 1
    if os.name == "nt":
        print(f"child_stop self-test: ok (Windows job object ended graceful, stubborn and grandchild in {death_took:.2f} s after parent TerminateProcess)")
    else:
        print(f"child_stop self-test: ok (SIGTERM ended one cleanly, 2 s grace then SIGKILL the other in {took:.1f} s; after parent SIGKILL graceful ended cleanly and stubborn+grandchild+guards exited in {death_took:.2f} s)")
    return 0


if __name__ == "__main__":
    if len(sys.argv) >= 6 and sys.argv[1] == "--guard" and sys.argv[5] == "--":
        sys.exit(_run_guard(int(sys.argv[2]), float(sys.argv[3]), sys.argv[4], sys.argv[6:]))
    if sys.argv[1:] == ["--self-test"]:
        sys.exit(_self_test())
    print("usage: child_stop.py --self-test")
    sys.exit(2)
