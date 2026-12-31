#!/usr/bin/env python3
"""platform.window_subsystem: Windows players are window programs, jage a console program (manual 04, "Window subsystem").

usage: window_subsystem.py <jage> <player> [<player> ...]
Reads the subsystem field of each PE header: 3 (console) for jage, 2 (window) for every player. Then starts the first player
offscreen where it finds no player.json and expects exit code 2, its first line on the stdout pipe, its error on the stderr pipe
and the same error, from its process id, in the system's debugger output, which this script reads as a debugger would."""
import ctypes, os, re, struct, subprocess, sys, threading

CONSOLE, WINDOW = 3, 2


def subsystem(path):
    with open(path, "rb") as f:
        head = f.read(4096)
    at = struct.unpack_from("<I", head, 0x3C)[0]
    if head[:2] != b"MZ" or head[at:at + 4] != b"PE\0\0":
        return None
    return struct.unpack_from("<H", head, at + 92)[0]


class DebuggerOutput:
    """The DBWIN_BUFFER protocol of OutputDebugString when no debugger is attached to the writer."""

    def __init__(self):
        from ctypes import wintypes as w
        k = ctypes.WinDLL("kernel32", use_last_error=True)
        k.CreateEventW.restype = w.HANDLE
        k.CreateEventW.argtypes = [ctypes.c_void_p, w.BOOL, w.BOOL, w.LPCWSTR]
        k.CreateFileMappingW.restype = w.HANDLE
        k.CreateFileMappingW.argtypes = [w.HANDLE, ctypes.c_void_p, w.DWORD, w.DWORD, w.DWORD, w.LPCWSTR]
        k.MapViewOfFile.restype = ctypes.c_void_p
        k.MapViewOfFile.argtypes = [w.HANDLE, w.DWORD, w.DWORD, w.DWORD, ctypes.c_size_t]
        k.WaitForSingleObject.argtypes = [w.HANDLE, w.DWORD]
        k.SetEvent.argtypes = [w.HANDLE]
        self.k = k
        self.ready = k.CreateEventW(None, False, True, "DBWIN_BUFFER_READY")
        self.taken = ctypes.get_last_error() == 183
        self.data = k.CreateEventW(None, False, False, "DBWIN_DATA_READY")
        mapping = k.CreateFileMappingW(w.HANDLE(-1), None, 0x04, 0, 4096, "DBWIN_BUFFER")
        self.view = k.MapViewOfFile(mapping, 0x04, 0, 0, 0) if mapping else None
        self.lines = []
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self.read, daemon=True)

    def read(self):
        while True:
            if self.k.WaitForSingleObject(self.data, 100) == 0:
                pid = ctypes.c_uint32.from_address(self.view).value
                self.lines.append((pid, ctypes.string_at(self.view + 4).decode("utf-8", "replace")))
                self.k.SetEvent(self.ready)
            elif self.stop.is_set():
                return


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    ok = True
    for path, want in [(sys.argv[1], CONSOLE)] + [(p, WINDOW) for p in sys.argv[2:]]:
        got = subsystem(path)
        good = got == want
        ok &= good
        print(f"{'ok  ' if good else 'FAIL'} {os.path.basename(path)}: subsystem {got}, expected {want} ({path})")

    out = DebuggerOutput()
    if out.taken or out.view is None:
        print("FAIL another debugger output reader holds DBWIN_BUFFER: this test needs to be its only reader")
        return 1
    out.thread.start()
    env = dict(os.environ, JAGE_BATCH="1")
    p = subprocess.Popen([sys.argv[2], "--offscreen"], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    stdout, stderr = p.communicate(timeout=120)
    out.stop.set()
    out.thread.join()
    error = re.compile(r"^FatalExit: [^\n]+ could not start: the player is not set up\.\n\nno player\.json beside ", re.M)
    first = stdout.splitlines()[0] if stdout else ""
    piped = p.returncode == 2 and first.startswith("jage ") and error.search(stderr) is not None
    ok &= piped
    print(f"{'ok  ' if piped else 'FAIL'} pipes of the window program: exit {p.returncode}, first line {first!r}, stderr {stderr[:200]!r}")
    mine = [text for pid, text in out.lines if pid == p.pid]
    debugged = any(error.match(text) for text in mine)
    ok &= debugged
    print(f"{'ok  ' if debugged else 'FAIL'} debugger output of pid {p.pid}: {mine[:3]!r}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
