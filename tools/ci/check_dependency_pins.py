#!/usr/bin/env python3
"""Every dependency the configure fetches is a pinned archive with a checked hash, fetched through cmake/JageDownload.cmake (manual 01, "Dependency downloads").
One line per finding, exit 1:
  - GIT_REPOSITORY, GIT_TAG, FetchContent_*, ExternalProject_Add: a git clone into the shared JAGE_DEPS_DIR is no hash, and two configures cloning at once break each other;
  - file(DOWNLOAD), file(ARCHIVE_EXTRACT) or file(UPLOAD) outside cmake/JageDownload.cmake: no retry, no partial file per build tree, no atomic extraction;
  - a git clone, fetch, pull or submodule command, or curl or wget, run by execute_process;
  - a call of jage_download or jage_fetch_archive without SHA256 or SHA512 or without a hash of that algorithm's length: a literal, a variable that the file sets to one, or a
    parameter of the function or macro around the call, whose own calls then carry the literal or the variable.
CMake command names count in any case; bracket arguments and comments ([[...]], [=[...]=]) are read as CMake reads them.
Usage: check_dependency_pins.py [repository root]; --self-test proves each finding on a tree of its own."""
import os
import pathlib
import re
import sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402

HELPER = "cmake/JageDownload.cmake"
# the scripts that run the helper over file:// URLs with digests they compute
HARNESS = ("tools/ci/download_retry_", "tools/ci/dependency_fetch_")
SKIP_DIRS = {"build", ".git", ".claude", "docs"}
DIGITS = {"SHA256": 64, "SHA512": 128}
# command -> (index of the algorithm argument, index of the hash argument)
FETCHERS = {"jage_download": (2, 3), "jage_fetch_archive": (3, 4)}
FETCH_COMMANDS = re.compile(r"^(fetchcontent_\w+|externalproject_add)$", re.I)
GIT_KEYWORDS = {"GIT_REPOSITORY", "GIT_TAG", "GIT_SHALLOW", "GIT_SUBMODULES", "SVN_REPOSITORY", "HG_REPOSITORY", "CVS_REPOSITORY"}
FETCH_PROGRAMS = re.compile(r"^(curl|wget|svn|hg)(\.exe)?$", re.I)
GIT_SUBCOMMANDS = {"clone", "fetch", "pull", "submodule", "ls-remote"}


def bracket(text, i):
    """(start of the content, end of the content, end of the whole) of the bracket argument or comment body [=*[ ... ]=*] at text[i], or None."""
    m = re.compile(r"\[(=*)\[").match(text, i)
    if not m:
        return None
    close = "]" + m.group(1) + "]"
    end = text.find(close, m.end())
    if end < 0:
        return m.end(), len(text), len(text)
    return m.end(), end, end + len(close)


def parse(text):
    """The commands of a CMake file as (name, [argument, ...], line): comments dropped, quotes and brackets stripped, nested parentheses kept in their argument."""
    commands = []
    i, n, line = 0, len(text), 1
    while i < n:
        c = text[i]
        if c == "\n":
            line += 1
            i += 1
        elif c.isspace():
            i += 1
        elif c == "#":
            b = bracket(text, i + 1)
            if b:
                line += text.count("\n", i, b[2])
                i = b[2]
            else:
                while i < n and text[i] != "\n":
                    i += 1
        else:
            m = re.compile(r"[A-Za-z_][A-Za-z0-9_]*\s*\(").match(text, i)
            if not m:
                i += 1
                continue
            name = m.group(0).rstrip("(").strip()
            start_line = line
            line += m.group(0).count("\n")
            i = m.end()
            args, depth = [], 0
            while i < n:
                c = text[i]
                if c == "\n":
                    line += 1
                    i += 1
                elif c.isspace():
                    i += 1
                elif c == "#":
                    b = bracket(text, i + 1)
                    if b:
                        line += text.count("\n", i, b[2])
                        i = b[2]
                    else:
                        while i < n and text[i] != "\n":
                            i += 1
                elif c == ")" and depth == 0:
                    i += 1
                    break
                elif c == "[" and bracket(text, i):
                    b = bracket(text, i)
                    args.append(text[b[0]:b[1]])
                    line += text.count("\n", i, b[2])
                    i = b[2]
                elif c == '"':
                    j = i + 1
                    while j < n and text[j] != '"':
                        j += 2 if text[j] == "\\" else 1
                    args.append(text[i + 1:j])
                    line += text.count("\n", i, j)
                    i = j + 1
                else:
                    j = i
                    while j < n and not text[j].isspace() and not (text[j] == ")" and depth == 0):
                        if text[j] == "(":
                            depth += 1
                        elif text[j] == ")":
                            depth -= 1
                        j += 1
                    args.append(text[i:j])
                    i = j
            commands.append((name, args, start_line))
    return commands


def hash_problem(arg, algo, sets, params):
    """None when `arg` is, or resolves to, a lower-case hex digest of `algo`'s length; else why not."""
    want = DIGITS[algo]
    if re.fullmatch(r"[0-9a-f]+", arg):
        return None if len(arg) == want else f"{len(arg)} hex digits, {algo} has {want}"
    m = re.fullmatch(r"\$\{([A-Za-z0-9_.+-]+)\}", arg)
    if m and m.group(1) in params:
        return None
    if m and m.group(1) in sets:
        bad = [v for v in sets[m.group(1)] if not re.fullmatch(rf"[0-9a-f]{{{want}}}", v)]
        return f"{m.group(1)} is set to something that is not {want} lower-case hex digits" if bad else None
    m = re.fullmatch(r"\$\{([A-Za-z0-9_.+-]+)\$\{[^}]*\}\}", arg)
    if m:
        found = [v for k, vs in sets.items() if k.startswith(m.group(1)) for v in vs]
        bad = [v for v in found if not re.fullmatch(rf"[0-9a-f]{{{want}}}", v)]
        return None if found and not bad else f"no digest of {want} hex digits is set under the name {m.group(1)}"
    return f"`{arg}` is no digest, no variable the file sets to one and no parameter of the wrapper"


def check_file(path, rel, findings):
    commands = parse(path.read_text(encoding="utf-8", errors="replace"))
    sets = {}
    for name, args, _ in commands:
        if name.lower() == "set" and len(args) >= 2:
            sets.setdefault(args[0], []).append(args[1])
    functions = []  # (name, parameters, first line, last line)
    open_function = None
    for name, args, line in commands:
        if name.lower() in ("function", "macro") and args:
            open_function = (args[0], args[1:], line)
        elif name.lower() in ("endfunction", "endmacro") and open_function:
            functions.append((open_function[0].lower(), open_function[1], open_function[2], line))
            open_function = None
    wrappers = {}  # wrapper name -> (index of its hash parameter, algorithm)
    is_helper = rel == HELPER
    is_harness = rel.startswith(HARNESS)
    for name, args, line in commands:
        lname = name.lower()
        if FETCH_COMMANDS.match(name):
            findings.append(f"{rel}:{line}: {name}: fetch through jage_fetch_archive (pinned archive, checked hash, atomic extraction)")
        if GIT_KEYWORDS & set(args):
            findings.append(f"{rel}:{line}: {sorted(GIT_KEYWORDS & set(args))[0]}: a git fetch has no checked hash; use the release or tag archive through jage_fetch_archive")
        if lname == "file" and args and args[0].upper() in ("DOWNLOAD", "ARCHIVE_EXTRACT", "UPLOAD") and not is_helper:
            findings.append(f"{rel}:{line}: file({args[0]}) outside {HELPER}: use jage_download or jage_fetch_archive")
        if lname == "execute_process" and "COMMAND" in args:
            cmd = args[args.index("COMMAND") + 1:][:3]
            first = cmd[0].replace("\\", "/").rsplit("/", 1)[-1] if cmd else ""
            if FETCH_PROGRAMS.match(first) or (re.match(r"^(git(\.exe)?|\$\{GIT_EXECUTABLE\})$", first, re.I) and GIT_SUBCOMMANDS & set(cmd[1:])):
                findings.append(f"{rel}:{line}: execute_process fetches with {first}: use jage_fetch_archive")
        if lname in FETCHERS and not is_helper and not is_harness:
            ia, ih = FETCHERS[lname]
            if len(args) <= ih or args[ia] not in DIGITS:
                findings.append(f"{rel}:{line}: {name} names no SHA256 or SHA512 and its hash")
                continue
            params = set()
            owner = next((f for f in functions if f[2] < line < f[3]), None)
            if owner:
                params = set(owner[1])
            problem = hash_problem(args[ih], args[ia], sets, params)
            if problem:
                findings.append(f"{rel}:{line}: {name}: {problem}")
            elif owner and args[ih].startswith("${") and args[ih][2:-1] in params:
                wrappers[owner[0]] = (owner[1].index(args[ih][2:-1]), args[ia])  # owner[0] is lower case
    for name, args, line in commands:  # the wrappers' own calls carry the hash
        if name.lower() in wrappers and not any(f[0] == name.lower() and f[2] == line for f in functions):
            index, algo = wrappers[name.lower()]
            problem = hash_problem(args[index], algo, sets, set()) if len(args) > index else "no hash argument"
            if problem:
                findings.append(f"{rel}:{line}: {name}: {problem}")


def scan(root):
    findings, files = [], []
    for directory, subdirs, names in os.walk(root):
        subdirs[:] = sorted(d for d in subdirs if d != "node_modules" and not (pathlib.Path(directory) == root and d in SKIP_DIRS))
        files += [pathlib.Path(directory) / n for n in sorted(names) if n == "CMakeLists.txt" or n.endswith(".cmake")]
    for p in files:
        check_file(p, p.relative_to(root).as_posix(), findings)
    return findings, len(files)


CASES = {
    "git clone": ('FetchContent_Declare(x GIT_REPOSITORY https://example.org/x.git GIT_TAG v1)\nFetchContent_MakeAvailable(x)\n',
                  ["FetchContent_Declare", "GIT_REPOSITORY", "FetchContent_MakeAvailable"]),
    "external project": ('ExternalProject_Add(x URL https://example.org/x.tar.gz)\n', ["ExternalProject_Add"]),
    "raw download": ('file(DOWNLOAD https://example.org/x.tar.gz "${D}/x.tar.gz")\nfile(ARCHIVE_EXTRACT INPUT x DESTINATION y)\n', ["file(DOWNLOAD)", "file(ARCHIVE_EXTRACT)"]),
    "git command": ('execute_process(COMMAND git clone https://example.org/x.git "${D}/x")\nexecute_process(COMMAND curl -O https://example.org/x)\n',
                    ["fetches with git", "fetches with curl"]),
    "no hash": ('jage_download("https://example.org/x" "${D}/x" _st)\n', ["names no SHA256 or SHA512"]),
    "short hash": ('jage_download("https://example.org/x" "${D}/x" SHA256 abcdef _st)\n', ["6 hex digits, SHA256 has 64"]),
    "variable that is no hash": ('set(H "not a hash")\njage_fetch_archive(n "https://example.org/x" "${D}/x.tar.gz" SHA256 ${H} "${D}/x" probe)\n', ["H is set to something"]),
    "unknown variable": ('jage_fetch_archive(n "https://example.org/x" "${D}/x.tar.gz" SHA512 ${NOWHERE} "${D}/x" probe)\n', ["no variable the file sets"]),
    "command in capitals": ('JAGE_DOWNLOAD("https://example.org/x" "${D}/x" _st)\n', ["JAGE_DOWNLOAD names no SHA256 or SHA512"]),
    "wrapper called in capitals": ('function(w url file sha)\n    jage_download("${url}" "${file}" SHA256 ${sha} _st)\nendfunction()\nW("https://example.org/x" "${D}/x" nothex)\n', ["W: `nothex`"]),
    "after a bracket argument with a quote": ('file(WRITE x [[a " b]])\nFetchContent_Declare(y GIT_REPOSITORY https://example.org/y.git)\n', ["FetchContent_Declare", "GIT_REPOSITORY"]),
    "after a bracket argument with brackets and a parenthesis": ('file(WRITE x [=[a ]] ) b]=])\nExternalProject_Add(z URL https://example.org/z.tar.gz)\n', ["ExternalProject_Add"]),
    "wrapper called without a hash": ('function(w url file sha)\n    jage_download("${url}" "${file}" SHA256 ${sha} _st)\nendfunction()\nw("https://example.org/x" "${D}/x" nothex)\n', ["w: `nothex`"]),
}
CLEAN = '''set(H "%s")
jage_fetch_archive(n "https://example.org/x" "${D}/x.tar.gz" SHA256 ${H} "${D}/x" probe FLAT)  # a comment (with parentheses)
function(w url file sha)
    jage_download("${url}" "${file}" SHA256 ${sha} _st)
endfunction()
w("https://example.org/x" "${D}/x" %s)
set(_pkg_a %s)
jage_download("u" "f" SHA512 "${_pkg_${name}}" _st)
#[=[ FetchContent_Declare(c GIT_REPOSITORY https://example.org/c.git) ]=]
file(WRITE x [[FetchContent_Declare(d GIT_REPOSITORY https://example.org/d.git)]])
W("https://example.org/x" "${D}/x" %s)
JAGE_DOWNLOAD("u" "f" SHA256 %s _st)
''' % ("a" * 64, "b" * 64, "c" * 128, "b" * 64, "a" * 64)


def self_test():
    failures = []
    with temp_dir("check-dependency-pins") as tmp:
        for name, (text, expected) in CASES.items():
            root = pathlib.Path(tmp) / name.replace(" ", "_")
            (root / "cmake").mkdir(parents=True)
            (root / "cmake" / "JageX.cmake").write_text(text)
            findings, _ = scan(root)
            joined = "\n".join(findings)
            missing = [e for e in expected if e not in joined]
            if missing:
                failures.append(f"{name}: no finding for {missing}; got {findings}")
        root = pathlib.Path(tmp) / "clean"
        (root / "cmake").mkdir(parents=True)
        (root / "cmake" / "JageX.cmake").write_text(CLEAN)
        (root / "cmake" / "JageDownload.cmake").write_text('file(DOWNLOAD u f)\nfile(ARCHIVE_EXTRACT INPUT a DESTINATION b)\n')
        findings, _ = scan(root)
        if findings:
            failures.append(f"a clean tree has findings: {findings}")
    for failure in failures:
        print(f"self-test failed: {failure}")
    if not failures:
        print("check_dependency_pins.py self-test: every finding is found, a clean tree has none")
    return 1 if failures else 0


def main():
    if len(sys.argv) > 1 and sys.argv[1] == "--self-test":
        return self_test()
    root = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[2]
    findings, count = scan(root)
    for line in findings:
        print(line)
    if not findings:
        print(f"check_dependency_pins.py: {count} CMake files, every fetch is a pinned archive with a checked hash")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
