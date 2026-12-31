#!/usr/bin/env python3
"""Every function of the platform's file code that can put bytes over a file that stands asks the one place that knows a file of a
newer engine, `detail::newer_engine_wrote` (manual chapter 11, "Files of a newer engine"). It reads two source files.

A function replaces when its body holds one of the calls or flags in REPLACES for its file. Such a function calls
`newer_engine_wrote`, or EXEMPT names it with the reason why no file of a listed format can stand at its target. One line per
finding, exit 1:
  - a replacing function that neither asks nor has a reason;
  - a reason for a function that is gone or replaces nothing, so the table stays the list of today's writers.
--self-test proves both findings on text of its own."""
import re
import sys
from pathlib import Path

ASK = "newer_engine_wrote("
FILES = {
    "engine/platform/src/posix/file_posix.cpp": [r"::rename\(", r"::renameat\(", r"\bO_TRUNC\b"],
    "engine/platform/src/win32/file_win32.cpp": [r"\bMOVEFILE_REPLACE_EXISTING\b", r"\bplace_over\(", r"\bcommit_over\(", r"\bCREATE_ALWAYS\b", r"\bTRUNCATE_EXISTING\b"],
}
EXEMPT = {
    "engine/platform/src/posix/file_posix.cpp": {
        "write_whole": "the inner half of write_file, which asks before it",
        "retarget_directory_link": "the target is a link to a folder, never a file",
        "rename_new": "the plain rename runs only where the exclusive one is missing, after the name was found free",
        "StdoutCapture::begin": "a capture file of the test and command code, made by the caller under a name of its own",
    },
    "engine/platform/src/win32/file_win32.cpp": {
        "place_over": "the inner half of the functions that replace, which ask before it",
        "commit_over": "place_over behind a flush",
        "write_whole": "the inner half of write_file, which asks before it",
        "StdoutCapture::begin": "a capture file of the test and command code, made by the caller under a name of its own",
    },
}
HEAD = re.compile(r"^(?!namespace\b|struct\b|class\b|enum\b|static_assert\b|#|//)[A-Za-z_][^;]*?\b((?:[A-Za-z_]\w*::)*~?[A-Za-z_]\w*)\([^;]*\)\s*(?:const\s*)?(?:noexcept\s*)?\{\s*$")


def functions(text):
    """(name, body) of every function that starts in column 0 and ends with a brace in column 0."""
    out, name, body = [], None, []
    for line in text.split("\n"):
        if name is None:
            m = HEAD.match(line)
            if m:
                name, body = m.group(1), []
                if line.rstrip().endswith("}"):
                    out.append((name, line))
                    name = None
        elif line.startswith("}"):
            out.append((name, "\n".join(body)))
            name = None
        else:
            body.append(line)
    return out


def findings(path, text, replaces, exempt):
    found, seen = [], set()
    for name, body in functions(text):
        bare = re.sub(r"^detail::", "", name)
        if not any(re.search(r, body) for r in replaces):
            continue
        seen.add(bare)
        if ASK not in body and bare not in exempt:
            found.append(f"{path}: {bare} can replace a file and does not ask detail::newer_engine_wrote; ask, or give the reason in tools/ci/check_file_writers.py")
    for name in sorted(set(exempt) - seen):
        found.append(f"{path}: {name} has a reason in tools/ci/check_file_writers.py and replaces no file here")
    return found


def self_test():
    text = "bool asks(int a) {\n    if (detail::newer_engine_wrote(p)) return false;\n    return ::rename(a, b) == 0;\n}\n\nbool forgets(int a) {\n    return ::rename(a, b) == 0;\n}\n\nbool reads(int a) {\n    return true;\n}\n"
    bad = findings("x.cpp", text, [r"::rename\("], {})
    gone = findings("x.cpp", text, [r"::rename\("], {"forgets": "a reason", "reads": "a reason"})
    ok = len(bad) == 1 and "forgets can replace" in bad[0] and len(gone) == 1 and "reads has a reason" in gone[0]
    print("check_file_writers.py self-test: " + ("both findings are found" if ok else f"failed: {bad} {gone}"))
    return 0 if ok else 1


def main():
    args = sys.argv[1:]
    if args and args[0] == "--self-test":
        return self_test()
    root = Path(args[0]) if args else Path(__file__).resolve().parents[2]
    found = []
    for path, replaces in FILES.items():
        found += findings(path, (root / path).read_text(encoding="utf-8"), replaces, EXEMPT[path])
    for line in found:
        print(line)
    if not found:
        print("check_file_writers.py: every function that can replace a file asks about a newer engine's file")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
