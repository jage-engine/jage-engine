#!/usr/bin/env python3
"""Check for leftover test temp entries and enforce scoped temp helpers (manual 01).

Modes:
  --check-dir <dir>            Fail if <dir> contains any entry.
  --guard <repo_root>          Static guard over engine, tests, cli and tools.
  --list-unmigrated <root>     Print files matching forbidden patterns outside PERMANENT_ALLOW.
  --remove-ended <dir> --pids <pid>...
                               Remove what the listed processes left in <dir> once they ended (a deadline's kill).
  --self-test [cmake_exe]      Verify check-dir, remove-ended, guard scanner, test_temp.py and JageTestTemp.cmake.
"""

from __future__ import annotations

import argparse
import io
import os
import re
import shutil
import stat
import subprocess
import sys
import time
import tokenize
from pathlib import Path

_SCRIPT_DIR = Path(__file__).resolve().parent
if str(_SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(_SCRIPT_DIR))

import test_temp  # noqa: E402

# Files permitted to call raw temp APIs directly, each with (exact_match_count, reason).
PERMANENT_ALLOW: dict[str, tuple[int, str]] = {
    "cmake/JageTestTemp.cmake": (12, "CMake jage_test_temp_dir helper implementation"),
    "engine/persist/src/commands.cpp": (1, "virtual mount content_root for content release (never created on disk)"),
    "engine/platform/include/jage/platform/file.hpp": (1, "platform::temp_directory() declaration"),
    "engine/platform/src/common/file_temp.cpp": (4, "platform::ScopedTempDir, process_temp_directory and sweep_dead_temp_dirs implementation, and their access inside an MCP call"),
    "engine/platform/src/common/confine.cpp": (2, "the place of the temp folder, to tell this process's own temp folders from others, and the temp folder as the working folder of a child of an MCP call that may write no folder; nothing is made there"),
    "engine/platform/src/posix/file_posix.cpp": (4, "platform::temp_directory() POSIX implementation and Android fallback"),
    "engine/platform/src/win32/file_win32.cpp": (2, "platform::temp_directory() Win32 implementation (GetTempPathW)"),
    "engine/player/src/annotate_store.cpp": (1, "the temp folder's path, which a saved note leaves out; nothing is made there"),
    "engine/player/tests/test_annotate.cpp": (1, "looks for the temp folder's path in a saved note; nothing is made there"),
    "engine/rhi/src/common/rhi_commands.cpp": (1, "writes jage-p-<pid>-rhi-*.actual diagnostic file on reference mismatch, swept on crash"),
    "engine/rhi/src/metal/metal_cache.cpp": (1, "names the process's temp folder in the owner note of a gpuarchiver folder; nothing is made there"),
    "engine/rhi/tests/test_reference.cpp": (1, "compares the temp folder an owner note names; nothing is made there"),
    "engine/test/src/test.cpp": (1, "names the file that takes the stacks of a child a test limit ends; read, printed and removed at once"),
    "tools/ci/check_test_temp.py": (9, "temp leak guard and self-test patterns"),
    "tools/ci/engine_zip.py": (1, "the packer's work folder beside the zip it makes, on that volume; no test, removed on every exit"),
    "tools/ci/test_temp.py": (1, "Python test_temp.temp_dir helper implementation"),
}

_DOTNET_SIX_CHAR_RX = re.compile(r"^[A-Za-z0-9]{6}$")
# sockaddr_un::sun_path less its terminator (tools/ci/lane_temp.py)
_SOCKET_PATH_LIMIT = 103 if sys.platform == "darwin" else 107

_CPP_EXTS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".m", ".mm"}
_CMAKE_EXTS = {".cmake"}

_CPP_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    ("temp_directory(", re.compile(r"\btemp_directory\s*\(")),
    ("temp_path(", re.compile(r"\btemp_path\s*\(")),
    ("mkdtemp(", re.compile(r"\bmkdtemp\s*\(")),
    ("mkstemp(", re.compile(r"\bmkstemp\s*\(")),
    ("tmpnam(", re.compile(r"\btmpnam\s*\(")),
    ("temp_directory_path(", re.compile(r"\btemp_directory_path\s*\(")),
    ("GetTempPath(", re.compile(r"\bGetTempPath[AW]?\s*\(")),
)

_PY_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    ("tempfile.*", re.compile(r"\btempfile\s*\.\s*(mkdtemp|mkstemp|TemporaryDirectory|NamedTemporaryFile|gettempdir)\b")),
    ("from tempfile import", re.compile(r"\bfrom\s+tempfile\s+import\b[^\n]*\b(mkdtemp|mkstemp|TemporaryDirectory|NamedTemporaryFile|gettempdir)\b")),
)

_CMAKE_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    ("$ENV{TMPDIR|TEMP|TMP}", re.compile(r"\$ENV\{(?:TMPDIR|TEMP|TMP)\}")),
)


def _strip_cpp_comments(text: str) -> str:
    out: list[str] = []
    i = 0
    n = len(text)
    in_str: str | None = None
    while i < n:
        ch = text[i]
        if in_str is not None:
            out.append(ch)
            if ch == "\\" and i + 1 < n:
                out.append(text[i + 1])
                i += 2
                continue
            if ch == in_str:
                in_str = None
            i += 1
            continue
        if ch in ('"', "'"):
            in_str = ch
            out.append(ch)
            i += 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            i += 2
            while i < n and text[i] != "\n":
                i += 1
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            i += 2
            while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                if text[i] == "\n":
                    out.append("\n")
                i += 1
            i += 2
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def _strip_python_comments_and_docstrings(text: str) -> str:
    lines = text.splitlines(keepends=True)
    masked = [list(line) for line in lines]
    try:
        tokens = list(tokenize.generate_tokens(io.StringIO(text).readline))
    except tokenize.TokenError:
        return text

    def _blank(start: tuple[int, int], end: tuple[int, int]) -> None:
        sr, sc = start
        er, ec = end
        for row in range(sr, er + 1):
            if row - 1 >= len(masked):
                continue
            row_chars = masked[row - 1]
            c0 = sc if row == sr else 0
            c1 = ec if row == er else len(row_chars)
            for c in range(c0, min(c1, len(row_chars))):
                if row_chars[c] not in ("\r", "\n"):
                    row_chars[c] = " "

    prev_meaningful = tokenize.NEWLINE
    for tok in tokens:
        ttype, _tstr, start, end, _line = tok
        if ttype == tokenize.COMMENT:
            _blank(start, end)
            continue
        if ttype == tokenize.STRING and prev_meaningful in (
            tokenize.NEWLINE,
            tokenize.NL,
            tokenize.INDENT,
            tokenize.DEDENT,
            tokenize.ENCODING,
        ):
            _blank(start, end)
            continue
        if ttype not in (tokenize.NL, tokenize.ENCODING):
            prev_meaningful = ttype
    return "".join("".join(row) for row in masked)


def _strip_cmake_comments(text: str) -> str:
    out: list[str] = []
    for line in text.splitlines(keepends=True):
        in_quote = False
        cleaned: list[str] = []
        i = 0
        while i < len(line):
            ch = line[i]
            if ch == "\\" and in_quote and i + 1 < len(line):
                cleaned.append(ch)
                cleaned.append(line[i + 1])
                i += 2
                continue
            if ch == '"':
                in_quote = not in_quote
                cleaned.append(ch)
                i += 1
                continue
            if ch == "#" and not in_quote:
                if line.endswith("\n"):
                    cleaned.append("\n")
                break
            cleaned.append(ch)
            i += 1
        out.append("".join(cleaned))
    return "".join(out)


def scan_text(kind: str, text: str) -> list[tuple[int, str]]:
    """Return (1-based line, pattern_name) matches for kind in {'cpp', 'py', 'cmake'}."""
    if kind == "cpp":
        cleaned = _strip_cpp_comments(text)
        patterns = _CPP_PATTERNS
    elif kind == "py":
        cleaned = _strip_python_comments_and_docstrings(text)
        patterns = _PY_PATTERNS
    elif kind == "cmake":
        cleaned = _strip_cmake_comments(text)
        patterns = _CMAKE_PATTERNS
    else:
        return []
    hits: list[tuple[int, str]] = []
    for lineno, line in enumerate(cleaned.splitlines(), 1):
        for label, rx in patterns:
            if rx.search(line):
                hits.append((lineno, label))
    return hits


def _iter_guarded_files(root: Path) -> list[tuple[str, Path, str]]:
    results: list[tuple[str, Path, str]] = []
    seen: set[str] = set()

    def _add(path: Path, kind: str) -> None:
        rel = path.relative_to(root).as_posix()
        if rel not in seen:
            seen.add(rel)
            results.append((rel, path, kind))

    engine_dir = root / "engine"
    if engine_dir.is_dir():
        for path in sorted(engine_dir.rglob("*")):
            if not path.is_file():
                continue
            if path.suffix in _CPP_EXTS:
                _add(path, "cpp")
            elif path.suffix == ".py":
                _add(path, "py")
            elif path.suffix in _CMAKE_EXTS or path.name == "CMakeLists.txt":
                _add(path, "cmake")

    cmake_dir = root / "cmake"
    if cmake_dir.is_dir():
        for path in sorted(cmake_dir.rglob("*")):
            if path.is_file() and (path.suffix in _CMAKE_EXTS or path.name == "CMakeLists.txt"):
                _add(path, "cmake")

    for cli_path in sorted((root / "cli").glob("*.cmake")) if (root / "cli").is_dir() else []:
        if cli_path.is_file():
            _add(cli_path, "cmake")

    tests_dir = root / "tests"
    if tests_dir.is_dir():
        for path in sorted(tests_dir.rglob("*")):
            if not path.is_file():
                continue
            if path.suffix in _CPP_EXTS:
                _add(path, "cpp")
            elif path.suffix == ".py":
                _add(path, "py")
            elif path.suffix in _CMAKE_EXTS or path.name == "CMakeLists.txt":
                _add(path, "cmake")

    for sub in ("ci", "gates", "android", "fuzz"):
        tdir = root / "tools" / sub
        if not tdir.is_dir():
            continue
        for path in sorted(tdir.rglob("*")):
            if not path.is_file():
                continue
            if path.suffix == ".py":
                _add(path, "py")
            elif path.suffix in _CMAKE_EXTS or path.name == "CMakeLists.txt":
                _add(path, "cmake")

    return results


def classify_entry(entry: Path) -> str:
    name = entry.name
    if name.startswith("jage-t-cmake-"):
        return "cmake-test-temp"
    if name.startswith("jage-t-"):
        return "test-temp"
    if name.startswith("jage-p-"):
        return "probe-or-runtime-temp"
    if name.startswith("jage"):
        return "jage-other"
    if name.startswith("clr-debug-pipe-") or name.startswith("dotnet-diagnostic-"):
        return "dotnet-clr-pipe"
    # a diagnostics socket the address size cut: its whole path is exactly what a socket path holds
    if "dotnet-diagnostic-".startswith(name) and len(str(entry)) == _SOCKET_PATH_LIMIT:
        return "dotnet-clr-pipe"
    if name == "NuGetScratch" or name.startswith("NuGet"):
        return "dotnet-nuget"
    if _DOTNET_SIX_CHAR_RX.match(name) and entry.is_dir():
        try:
            kids = [c.name for c in entry.iterdir()]
        except OSError:
            kids = []
        if not kids or any(
            k.startswith("dotnet-sdk-advertising") or k.startswith("microsoft.net.workloads")
            for k in kids
        ):
            return "dotnet-sdk-temp"
    return "other"


def classify_leftovers(target: Path, leftovers: list[str]) -> dict[str, list[str]]:
    grouped: dict[str, list[str]] = {}
    for name in leftovers:
        cls = classify_entry(target / name)
        grouped.setdefault(cls, []).append(name)
    return dict(sorted(grouped.items()))


def describe_entry(entry: Path) -> str:
    """The entry's full path and kind, for an entry no class names."""
    try:
        mode = entry.lstat().st_mode
    except OSError:
        return f"{entry} (gone)"
    kinds = ((stat.S_ISSOCK, "socket"), (stat.S_ISLNK, "link"), (stat.S_ISDIR, "folder"), (stat.S_ISFIFO, "fifo"), (stat.S_ISREG, "file"))
    kind = next((k for test, k in kinds if test(mode)), "other")
    return f"{entry} ({kind}, {len(str(entry))} characters)"


def _finder_file(entry: Path) -> bool:
    """The Finder writes .DS_Store into a folder it shows; no test makes it."""
    return entry.name == ".DS_Store" and stat.S_ISREG(entry.lstat().st_mode)


def check_dir(target: Path) -> tuple[bool, list[str]]:
    if not target.is_dir():
        return False, [f"temp dir does not exist: {target}"]
    leftovers = [entry.name for entry in sorted(target.iterdir(), key=lambda p: p.name) if not _finder_file(entry)]
    return len(leftovers) == 0, leftovers


_ENDED_OWNER_RX = re.compile(r"^(?:jage-t-|jage-p-|clr-debug-pipe-|dotnet-diagnostic-)([0-9]+)-")


def remove_ended(target: Path, pids: list[int]) -> tuple[list[str], list[str]]:
    """Removes the entries a listed process that no longer runs left in <target>; returns the removed and the failed names."""
    listed = set(pids)
    removed: list[str] = []
    failed: list[str] = []
    for entry in sorted(target.iterdir(), key=lambda e: e.name):
        match = _ENDED_OWNER_RX.match(entry.name)
        if not match or int(match.group(1)) not in listed or test_temp.process_alive(int(match.group(1))):
            continue
        if entry.is_dir() and not entry.is_symlink():
            if (entry / test_temp._KEEP_SENTINEL).exists():
                continue
            ok = test_temp.remove_tree(entry, retry=False)
        else:
            try:
                entry.unlink()
                ok = True
            except OSError:
                ok = False
        (removed if ok else failed).append(entry.name)
    return removed, failed


def run_guard(root: Path, list_only: bool = False) -> int:
    files = _iter_guarded_files(root)
    unmigrated_hits: dict[str, list[tuple[int, str]]] = {}
    unexpected: list[str] = []

    seen_allowed: set[str] = set()
    for rel, path, kind in files:
        text = path.read_text(encoding="utf-8", errors="replace")
        hits = scan_text(kind, text)
        if rel in PERMANENT_ALLOW:
            seen_allowed.add(rel)
            expected_count, _reason = PERMANENT_ALLOW[rel]
            if not list_only and len(hits) != expected_count:
                unexpected.append(
                    f"{rel}: PERMANENT_ALLOW pins {expected_count} match(es), found {len(hits)}"
                )
            continue
        if not hits:
            continue
        if list_only:
            unmigrated_hits[rel] = hits
            continue
        for lineno, label in hits:
            unexpected.append(f"{rel}:{lineno}: forbidden temp API {label}")

    if not list_only:
        for rel in sorted(set(PERMANENT_ALLOW) - seen_allowed):
            unexpected.append(f"{rel}: listed in PERMANENT_ALLOW but not scanned")

    if list_only:
        for rel in sorted(unmigrated_hits):
            print(rel)
        print(f"# total: {len(unmigrated_hits)} files", file=sys.stderr)
        return 0

    if unexpected:
        for msg in unexpected:
            print(f"FAIL {msg}")
        print(f"test_temp_guard: {len(unexpected)} issue(s)")
        return 1
    print(f"test_temp_guard: ok ({len(files)} files scanned, {len(PERMANENT_ALLOW)} allowed)")
    return 0


def _find_dead_pid() -> int:
    self_pid = os.getpid()
    for candidate in range(4000000, 200000, -997):
        if candidate != self_pid and not test_temp.process_alive(candidate):
            return candidate
    raise RuntimeError("could not find an unused pid")


def run_self_test(cmake_exe: str | None) -> int:
    failures: list[str] = []

    def check(cond: bool, msg: str) -> None:
        if not cond:
            failures.append(msg)
            print(f"FAIL {msg}")

    # 1. check_dir
    with test_temp.temp_dir("selftest-checkdir") as base:
        ok, left = check_dir(base)
        check(ok and not left, "empty dir passes check_dir")
        (base / ".DS_Store").mkdir()
        ok, left = check_dir(base)
        check((not ok) and left == [".DS_Store"], "a folder named .DS_Store fails check_dir")
        (base / ".DS_Store").rmdir()
        (base / ".DS_Store").write_bytes(b"finder")
        ok, left = check_dir(base)
        check(ok and not left, "the Finder's .DS_Store passes check_dir")
        (base / "jage-stray").mkdir()
        ok, left = check_dir(base)
        check((not ok) and left == ["jage-stray"], "stray jage* dir fails check_dir")
        (base / "random-file.txt").write_text("x", encoding="utf-8")
        ok, left = check_dir(base)
        check((not ok) and left == ["jage-stray", "random-file.txt"], "non-jage* file fails check_dir")
        (base / "jage-t-1-0-a").mkdir()
        (base / "jage-t-cmake-1-0-b").mkdir()
        (base / "jage-p-1-0-c").mkdir()
        (base / "NuGetScratch").mkdir()
        (base / "clr-debug-pipe-1-2-in").write_text("", encoding="utf-8")
        (base / "Ab12Cd").mkdir()
        _, left_all = check_dir(base)
        grouped = classify_leftovers(base, left_all)
        check(
            grouped == {
                "cmake-test-temp": ["jage-t-cmake-1-0-b"],
                "dotnet-clr-pipe": ["clr-debug-pipe-1-2-in"],
                "dotnet-nuget": ["NuGetScratch"],
                "dotnet-sdk-temp": ["Ab12Cd"],
                "other": ["random-file.txt"],
                "probe-or-runtime-temp": ["jage-p-1-0-c"],
                "jage-other": ["jage-stray"],
                "test-temp": ["jage-t-1-0-a"],
            },
            f"classify_leftovers groups entries by class (got {grouped})",
        )
        # a cut socket name counts only where its whole path is what a socket path holds
        pad = _SOCKET_PATH_LIMIT - len(str(base)) - 1 - 1 - len("dotnet-diagnost")
        check(pad >= 1, f"the self-test's folder {base} leaves room for a folder that cuts a socket name")
        if pad >= 1:
            deep = base / ("p" * pad)
            deep.mkdir()
            (deep / "dotnet-diagnost").write_text("", encoding="utf-8")
            (deep / "dotnet-diag").write_text("", encoding="utf-8")
            check(classify_entry(deep / "dotnet-diagnost") == "dotnet-clr-pipe", "a name cut at the socket path's size is a runtime's socket")
            check(classify_entry(deep / "dotnet-diag") == "other", "a shorter dotnet-diag... entry there is no cut socket name")
            (deep / "dotnet-diagnost").unlink()
            (deep / "dotnet-diag").unlink()
            deep.rmdir()
        described = describe_entry(base / "random-file.txt")
        check(described.startswith(str(base / "random-file.txt")) and "(file, " in described, f"describe_entry names the full path and the kind (got {described})")

    # 1a. rmtree's folder that another process's sweep took counts as removed; one that does not open leaves the tree, without a TypeError
    for fault in ("taken", "denied") if shutil.rmtree.avoids_symlink_attacks else ():
        with test_temp.temp_dir("selftest-race") as base:
            tree = base / "dead"
            (tree / fault).mkdir(parents=True)
            real_open, met = os.open, []

            def faulty_open(path, flags, mode=0o777, *, dir_fd=None):
                if path == fault and dir_fd is not None and not met:
                    met.append(path)
                    if fault == "denied":
                        raise PermissionError(13, "denied", path)
                    os.rmdir(path, dir_fd=dir_fd)
                return real_open(path, flags, mode, dir_fd=dir_fd)

            os.open = faulty_open
            try:
                removed = test_temp.remove_tree(tree, retry=False)
            except TypeError as e:
                removed = str(e)
            finally:
                os.open = real_open
            check(bool(met) and removed is (not tree.exists()) and (fault == "denied" or removed is True), f"remove_tree meets a folder {fault} while it walks (got {removed})")

    # 1b. remove_ended: only a listed process that ended loses its entries
    with test_temp.temp_dir("selftest-ended") as base:
        ended = _find_dead_pid()
        other = next(c for c in range(ended - 997, 200000, -997) if not test_temp.process_alive(c))
        live = os.getpid()
        for name in (f"jage-t-{ended}-0-a", f"jage-p-{ended}-1-b", f"jage-t-{other}-0-c", f"jage-t-{live}-0-d", f"jage-t-{ended}-2-kept"):
            (base / name).mkdir()
        (base / f"jage-t-{ended}-0-a" / "f.txt").write_text("x", encoding="utf-8")
        (base / f"jage-t-{ended}-2-kept" / test_temp._KEEP_SENTINEL).write_text("keep\n", encoding="utf-8")
        for name in (f"clr-debug-pipe-{ended}-7-in", f"dotnet-diagnostic-{ended}-7-socket", "random-file.txt"):
            (base / name).write_text("", encoding="utf-8")
        removed, failed = remove_ended(base, [ended, live])
        expected = sorted([f"clr-debug-pipe-{ended}-7-in", f"dotnet-diagnostic-{ended}-7-socket", f"jage-p-{ended}-1-b", f"jage-t-{ended}-0-a"])
        check(removed == expected and not failed, f"remove_ended removes the ended listed process's entries (got {removed}, failed {failed})")
        _, left = check_dir(base)
        check(left == sorted(["random-file.txt", f"jage-t-{other}-0-c", f"jage-t-{live}-0-d", f"jage-t-{ended}-2-kept"]),
              f"remove_ended keeps an unlisted, a running process's, a kept and an unowned entry (left {left})")

    # 2. static guard scanner
    cpp_bad = "\n".join([
        "// temp_directory() in comment",
        "/* temp_path(\"a\") in block comment */",
        "auto a = temp_directory();",
        "auto b = temp_path(\"x\");",
        "mkdtemp(p); mkstemp(p); tmpnam(p);",
        "std::filesystem::temp_directory_path();",
        "GetTempPathW(1, buf);",
    ])
    cpp_hits = scan_text("cpp", cpp_bad)
    check(len(cpp_hits) == 7, f"cpp scanner catches 7 patterns and skips comments (got {cpp_hits})")

    py_bad = "\n".join([
        '"""tempfile.TemporaryDirectory() in docstring"""',
        "# tempfile.mkdtemp() in comment",
        "d = tempfile.TemporaryDirectory()",
        "a = tempfile.mkdtemp()",
        "b = tempfile.mkstemp()",
        "c = tempfile.NamedTemporaryFile()",
        "e = tempfile.gettempdir()",
        "from tempfile import TemporaryDirectory",
    ])
    py_hits = scan_text("py", py_bad)
    check(len(py_hits) == 6, f"python scanner catches 6 patterns and skips comments/docstrings (got {py_hits})")

    cmake_bad = "\n".join([
        "# $ENV{TMPDIR} in comment",
        "set(ENV{TMPDIR} /x)",
        'set(a "$ENV{TMPDIR}")',
        'set(b "$ENV{TEMP}")',
        'set(c "$ENV{TMP}")',
    ])
    cmake_hits = scan_text("cmake", cmake_bad)
    check(len(cmake_hits) == 3, f"cmake scanner catches 3 $ENV reads and ignores comments/writes (got {cmake_hits})")

    # 3. test_temp.py lifecycle, read-only cleanup, JAGE_KEEP_TEST_TEMP=1, dead-owner sweep, V2-M2 cmake skip
    check(test_temp.process_alive(os.getpid()), "process_alive(self) is True")
    dead_pid = _find_dead_pid()
    check(not test_temp.process_alive(dead_pid), "process_alive(dead) is False")
    if os.path.isdir("/proc/self"):
        # an ended child nobody reaped yet: what an orphan stays under a container's first process that never reaps
        zombie = subprocess.Popen([sys.executable, "-X", "utf8", "-I", "-c", "pass"])

        def state() -> bytes:
            try:
                with open(f"/proc/{zombie.pid}/stat", "rb") as f:
                    line = f.read()
            except OSError:
                return b""
            return line[line.rfind(b")") + 2:][:1]

        state_by = time.monotonic() + 10.0
        while time.monotonic() < state_by and state() != b"Z":
            time.sleep(0.02)
        check(state() == b"Z", f"/proc names the ended, unreaped child {zombie.pid} a zombie")
        check(not test_temp.process_alive(zombie.pid), "process_alive(zombie) is False: the child ended, only its reaping is left")
        zombie.wait()

    with test_temp.temp_dir("selftest-py") as iso:
        old_keep = os.environ.get("JAGE_KEEP_TEST_TEMP")
        old_env = {k: os.environ.get(k) for k in ("TMPDIR", "TEMP", "TMP")}
        try:
            os.environ.pop("JAGE_KEEP_TEST_TEMP", None)
            for k in ("TMPDIR", "TEMP", "TMP"):
                os.environ[k] = str(iso)
            # normal + read-only cleanup
            created: Path | None = None
            with test_temp.temp_dir("ro") as d:
                created = d
                sub = d / "rosub"
                sub.mkdir()
                f = sub / "f.txt"
                f.write_text("hi", encoding="utf-8")
                os.chmod(f, 0o444)
                os.chmod(sub, 0o555)
            check(created is not None and not created.exists(), "test_temp removes read-only dir on exit")

            # exception cleanup
            exc_dir: Path | None = None
            try:
                with test_temp.temp_dir("exc") as d:
                    exc_dir = d
                    (d / "a").write_text("1", encoding="utf-8")
                    raise ValueError("boom")
            except ValueError:
                pass
            check(exc_dir is not None and not exc_dir.exists(), "test_temp removes dir on exception")

            # JAGE_KEEP_TEST_TEMP=1
            os.environ["JAGE_KEEP_TEST_TEMP"] = "1"
            kept_dir: Path | None = None
            with test_temp.temp_dir("kept") as d:
                kept_dir = d
                (d / "x").write_text("1", encoding="utf-8")
            check(kept_dir is not None and kept_dir.is_dir() and (kept_dir / ".jage-keep").exists(),
                  "JAGE_KEEP_TEST_TEMP=1 keeps dir and writes .jage-keep")
            os.environ.pop("JAGE_KEEP_TEST_TEMP", None)

            # dead-owner sweep
            stale = iso / f"jage-t-{dead_pid}-0-stale"
            kept_dead = iso / f"jage-t-{dead_pid}-1-kept"
            live_other = iso / f"jage-t-{os.getpid()}-99999-live"
            cmake_dir = iso / "jage-t-cmake-deadbeef-1-other"
            foreign = iso / "jage-unrelated"
            for p in (stale, kept_dead, live_other, cmake_dir, foreign):
                p.mkdir()
            (kept_dead / ".jage-keep").write_text("keep\n", encoding="utf-8")
            test_temp.sweep_dead_temp_dirs(iso)
            check(not stale.exists(), "Python sweep removes dead jage-t-<pid>-* dir")
            check(kept_dead.is_dir(), "Python sweep preserves .jage-keep dir")
            check(live_other.is_dir(), "Python sweep preserves live pid dir")
            check(cmake_dir.is_dir(), "Python sweep skips jage-t-cmake-* (V2-M2)")
            check(foreign.is_dir(), "Python sweep skips foreign jage-* dir")

            # remove_tree clears read-only files and directories (package store entries are read-only on Windows)
            ro_root = iso / "ro-store"
            ro_leaf = ro_root / "1.0.0"
            ro_leaf.mkdir(parents=True)
            ro_file = ro_leaf / "package.json"
            ro_file.write_text("{}", encoding="utf-8")
            os.chmod(ro_file, stat.S_IREAD)
            if os.name != "nt":
                os.chmod(ro_leaf, stat.S_IRUSR | stat.S_IXUSR)
                os.chmod(ro_root, stat.S_IRUSR | stat.S_IXUSR)
            check(test_temp.remove_tree(ro_root) and not ro_root.exists(), "remove_tree deletes read-only package store tree")
            if os.name != "nt":
                outside = iso / "outside-ro.txt"
                outside.write_text("keep-mode", encoding="utf-8")
                os.chmod(outside, stat.S_IREAD)
                link_tree = iso / "link-tree"
                link_tree.mkdir()
                (link_tree / "ext-link").symlink_to(outside)
                try:
                    check(
                        test_temp.remove_tree(link_tree) and not link_tree.exists(),
                        "remove_tree removes directory containing external symlink",
                    )
                    check(
                        (os.stat(outside).st_mode & stat.S_IWUSR) == 0,
                        "remove_tree does not chmod external symlink target",
                    )
                finally:
                    os.chmod(outside, stat.S_IRUSR | stat.S_IWUSR)
        finally:
            if old_keep is None:
                os.environ.pop("JAGE_KEEP_TEST_TEMP", None)
            else:
                os.environ["JAGE_KEEP_TEST_TEMP"] = old_keep
            for k, v in old_env.items():
                if v is None:
                    os.environ.pop(k, None)
                else:
                    os.environ[k] = v

    # 4. cmake/JageTestTemp.cmake via cmake -P
    if cmake_exe:
        repo_root = _SCRIPT_DIR.parent.parent
        helper = (repo_root / "cmake" / "JageTestTemp.cmake").as_posix()
        with test_temp.temp_dir("selftest-cmake") as iso:
            env = os.environ.copy()
            env.pop("JAGE_KEEP_TEST_TEMP", None)
            env["TMPDIR"] = str(iso)
            env["TEMP"] = str(iso)
            env["TMP"] = str(iso)

            # a folder counts as named at the end of a value and before a separator, not where another folder's name begins with it
            names_script = iso / "names.cmake"
            names_script.write_text(
                f'include("{helper}")\n'
                'foreach(_case "ON|a \\"/w/jage\\" b" "ON|<Path>/w/jage</Path>" "ON|/w/jage/csharp" "ON|/w/jage" "ON|/w/jage-logs/t /w/jage/x" "ON|C:/w/jage\\\\x"\n'
                '        "OFF|/w/jage-logs/tmp/home" "OFF|/w/jage2" "OFF|/w/jage.old/x and /w/jage_b" "OFF|/w/other" "OFF|")\n'
                '    string(REGEX MATCH "^(ON|OFF)[|](.*)$" _all "${_case}")\n'
                '    set(_want ${CMAKE_MATCH_1})\n'
                '    jage_test_names_folder(_named "${CMAKE_MATCH_2}" "/w/jage")\n'
                '    if(NOT _named STREQUAL _want)\n'
                '        message(FATAL_ERROR "jage_test_names_folder says ${_named} for: ${_case}")\n'
                '    endif()\n'
                'endforeach()\n',
                encoding="utf-8",
            )
            r = subprocess.run([cmake_exe, "-P", str(names_script)], env=env, capture_output=True, text=True, check=False)
            check(r.returncode == 0, f"jage_test_names_folder tells a folder from one whose name begins with it (stderr={r.stderr.strip()})")

            # seed an old dead cmake folder, a young unlocked cmake folder, a kept old cmake folder, and a non-cmake folder
            old_ts = time.time() - 120.0
            dead_cm = iso / "jage-t-cmake-01234567-1-dead"
            dead_cm.mkdir()
            (dead_cm / ".owner").write_text("", encoding="utf-8")
            os.utime(dead_cm / ".owner", (old_ts, old_ts))
            os.utime(dead_cm, (old_ts, old_ts))

            young_cm = iso / "jage-t-cmake-11223344-1-young"
            young_cm.mkdir()
            (young_cm / ".owner").write_text("", encoding="utf-8")

            kept_cm = iso / "jage-t-cmake-89abcdef-1-kept"
            kept_cm.mkdir()
            (kept_cm / ".owner").write_text("", encoding="utf-8")
            (kept_cm / ".jage-keep").write_text("keep\n", encoding="utf-8")
            os.utime(kept_cm / ".owner", (old_ts, old_ts))
            os.utime(kept_cm, (old_ts, old_ts))

            other_t = iso / f"jage-t-{dead_pid}-0-other"
            other_t.mkdir()

            # live cmake holder: creates its folder inside a function() and holds the .owner lock while another script sweeps
            ready_file = iso / "holder.ready"
            release_file = iso / "holder.release"
            holder_script = iso / "holder.cmake"
            holder_script.write_text(
                f'include("{helper}")\n'
                'function(_make_inside out_var)\n'
                '    jage_test_temp_dir(_d "live")\n'
                '    set(${out_var} "${_d}" PARENT_SCOPE)\n'
                'endfunction()\n'
                '_make_inside(D)\n'
                'file(WRITE "${D}/held.txt" "live")\n'
                f'file(WRITE "{ready_file.as_posix()}" "${{D}}")\n'
                'foreach(_i RANGE 1 400)\n'
                f'    if(EXISTS "{release_file.as_posix()}")\n'
                '        break()\n'
                '    endif()\n'
                '    execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 0.05)\n'
                'endforeach()\n'
                'jage_test_temp_cleanup()\n',
                encoding="utf-8",
            )
            ok_script = iso / "ok.cmake"
            ok_script.write_text(
                f'include("{helper}")\n'
                'jage_test_temp_dir(D "ok")\n'
                'file(WRITE "${D}/hello.txt" "ok")\n'
                'jage_test_temp_cleanup()\n',
                encoding="utf-8",
            )
            holder_proc = subprocess.Popen([cmake_exe, "-P", str(holder_script)], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            live_dir: Path | None = None
            try:
                deadline = time.monotonic() + 15.0
                while time.monotonic() < deadline and not ready_file.exists():
                    time.sleep(0.02)
                check(ready_file.exists(), "live cmake holder created its temp folder")
                if ready_file.exists():
                    live_dir = Path(ready_file.read_text(encoding="utf-8").strip())
                    # backdate the live folder past the 60 s age threshold so only the active .owner lock protects it
                    os.utime(live_dir / ".owner", (old_ts, old_ts))
                    os.utime(live_dir, (old_ts, old_ts))
                r = subprocess.run([cmake_exe, "-P", str(ok_script)], env=env, capture_output=True, text=True, check=False)
                check(r.returncode == 0, f"cmake ok script exited 0 (stderr={r.stderr.strip()})")
                check(not dead_cm.exists(), "cmake sweep removed old unlocked dead jage-t-cmake-* dir")
                check(young_cm.is_dir(), "cmake sweep preserved young unlocked jage-t-cmake-* dir")
                check(live_dir is not None and live_dir.is_dir() and (live_dir / "held.txt").exists(),
                      "cmake sweep preserved old jage-t-cmake-* dir held by a live second cmake -P process")
                check(kept_cm.is_dir(), "cmake sweep preserved .jage-keep dir")
                check(other_t.is_dir(), "cmake sweep left jage-t-<pid>-* untouched")
                rem = [p.name for p in iso.iterdir() if p.name.startswith("jage-t-cmake-") and p.name.endswith("-ok")]
                check(not rem, f"cmake ok script cleaned up its dir (left={rem})")
            finally:
                release_file.write_text("go\n", encoding="utf-8")
                h_out, h_err = holder_proc.communicate(timeout=15)
                check(holder_proc.returncode == 0, f"live cmake holder exited 0 (stderr={h_err.strip()})")
            check(live_dir is not None and not live_dir.exists(),
                  "cmake folder created inside a function() was cleaned up by jage_test_temp_cleanup()")

            fail_script = iso / "fail.cmake"
            fail_script.write_text(
                f'include("{helper}")\n'
                'jage_test_temp_dir(D "fail")\n'
                'file(WRITE "${D}/hello.txt" "fail")\n'
                'jage_test_fail("expected failure")\n',
                encoding="utf-8",
            )
            r = subprocess.run([cmake_exe, "-P", str(fail_script)], env=env, capture_output=True, text=True, check=False)
            check(r.returncode != 0, "cmake jage_test_fail exited non-zero")
            rem = [p.name for p in iso.iterdir() if p.name.startswith("jage-t-cmake-") and p.name.endswith("-fail")]
            check(not rem, f"cmake jage_test_fail cleaned up its dir (left={rem})")

            env_keep = env.copy()
            env_keep["JAGE_KEEP_TEST_TEMP"] = "1"
            r = subprocess.run([cmake_exe, "-P", str(ok_script)], env=env_keep, capture_output=True, text=True, check=False)
            check(r.returncode == 0, "cmake keep script exited 0")
            kept_cm_dirs = [p for p in iso.iterdir() if p.name.startswith("jage-t-cmake-") and p.name.endswith("-ok")]
            check(len(kept_cm_dirs) == 1 and (kept_cm_dirs[0] / ".jage-keep").exists(),
                  f"cmake JAGE_KEEP_TEST_TEMP=1 kept dir with .jage-keep (found={kept_cm_dirs})")

    if failures:
        print(f"test_temp_self_test: {len(failures)} failure(s)")
        return 1
    print("test_temp_self_test: ok")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Check test temp directories and guard raw temp APIs.")
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--check-dir", type=Path, help="Fail if any unexpected entry remains in this temp folder.")
    group.add_argument("--guard", type=Path, help="Run the static guard over the repository root.")
    group.add_argument("--list-unmigrated", type=Path, help="List files matching forbidden patterns outside PERMANENT_ALLOW.")
    group.add_argument("--self-test", nargs="?", const="", default=None, help="Run self-tests (optional path to cmake).")
    group.add_argument("--remove-ended", type=Path, help="Remove the entries the processes of --pids left here, once they ended.")
    parser.add_argument("--pids", type=int, nargs="+", default=[], help="The processes a deadline ended (with --remove-ended).")
    args = parser.parse_args(argv)

    if args.remove_ended is not None:
        if not args.remove_ended.is_dir():
            print(f"FAIL temp dir does not exist: {args.remove_ended}")
            return 1
        removed, failed = remove_ended(args.remove_ended, args.pids)
        ended = " ".join(str(p) for p in args.pids) or "none"
        if removed:
            print(f"the processes the deadline ended (pids {ended}) left {len(removed)} temp entries in {args.remove_ended}, removed: {', '.join(removed)}")
        else:
            print(f"the processes the deadline ended (pids {ended}) left no temp entry in {args.remove_ended}")
        if failed:
            print(f"FAIL could not remove {len(failed)} of their entries: {', '.join(failed)}")
            return 1
        return 0

    if args.check_dir is not None:
        ok, leftovers = check_dir(args.check_dir)
        if not ok:
            if not args.check_dir.is_dir():
                print(f"FAIL {leftovers[0]}")
                return 1
            grouped = classify_leftovers(args.check_dir, leftovers)
            print(
                f"FAIL test temp folder {args.check_dir} has {len(leftovers)} leftover entry(ies):"
            )
            for cls, names in grouped.items():
                shown = ", ".join(names[:10])
                more = f" (+{len(names) - 10} more)" if len(names) > 10 else ""
                print(f"  [{cls}] {len(names)}: {shown}{more}")
                if cls == "other":
                    for name in names:
                        print(f"    {describe_entry(args.check_dir / name)}")
            return 1
        print(f"check_test_temp: ok (0 entries left in {args.check_dir})")
        return 0
    if args.guard is not None:
        return run_guard(args.guard.resolve(), list_only=False)
    if args.list_unmigrated is not None:
        return run_guard(args.list_unmigrated.resolve(), list_only=True)
    return run_self_test(args.self_test or None)


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
