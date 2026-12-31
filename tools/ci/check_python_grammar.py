#!/usr/bin/env python3
"""Every tracked Python file parses on the oldest Python a machine of the tree runs (manual 01, "Python the tools run on").

Python 3.12 allows a backslash, the enclosing quote, a line break and a comment inside an f-string's expression part;
Python 3.9 to 3.11 refuse each with a SyntaxError. A machine whose CMake finds an older Python (the Xcode Python of a Mac is 3.9) then fails the
tool tests of a file a newer Python accepts. On Python 3.12 and newer this check reads the f-string tokens; on an older
Python compiling the file is the check.
"""
from __future__ import annotations

import io
import pathlib
import subprocess
import sys
import tokenize

NEW_TOKENS = sys.version_info >= (3, 12)


def findings_of(text: str, name: str) -> list[str]:
    try:
        compile(text, name, "exec")
    except SyntaxError as error:
        return [f"{name}:{error.lineno}: {error.msg}"]
    if not NEW_TOKENS:
        return []
    found: list[str] = []
    strings: list[list] = []

    def refused(line: int, what: str) -> None:
        found.append(f"{name}:{line}: {what} inside an f-string's expression part (Python before 3.12 refuses it)")

    for token in tokenize.generate_tokens(io.StringIO(text).readline):
        outer = [quote for quote, depth in strings if depth > 0]
        if token.type == tokenize.FSTRING_START:
            quote = token.string.lstrip("rRbBfFuU")
            if any(len(q) == 1 and quote.startswith(q) for q in outer):
                refused(token.start[0], "the f-string's own quote")
            strings.append([quote, 0])
        elif not strings:
            continue
        elif token.type == tokenize.FSTRING_END:
            strings.pop()
        elif token.type == tokenize.FSTRING_MIDDLE:
            if "\\" in token.string and [q for q, depth in strings[:-1] if depth > 0]:
                refused(token.start[0], "a backslash")
        elif token.type == tokenize.OP and token.string in ("{", "}"):
            strings[-1][1] += 1 if token.string == "{" else -1
        elif outer:
            if token.type in (tokenize.NL, tokenize.COMMENT) and any(len(q) == 1 for q in outer):
                refused(token.start[0], "a line break or comment")
            elif "\\" in token.string or "\\\n" in token.line[: token.start[1]].rsplit("{", 1)[-1]:
                refused(token.start[0], "a backslash")
            elif token.type == tokenize.STRING and any(len(q) == 1 and token.string.lstrip("rRbBuU").startswith(q) for q in outer):
                refused(token.start[0], "the f-string's own quote")
    return found


def tracked(root: pathlib.Path) -> list[pathlib.Path]:
    listed = subprocess.run(["git", "-C", str(root), "ls-files", "-z", "--", "*.py"], capture_output=True, check=True).stdout
    return [root / name for name in listed.decode("utf-8").split("\0") if name]


def self_test() -> int:
    cases = [
        ('x = f"{len(r\'a\\b\')}"\n', 1),
        ('y = f"{d["k"]}"\n', 1),
        ('z = f"{d[\'k\']} \\n {1 + 2}"\n', 0),
        ('w = f"""{d["k"]}"""\n', 0),
        ("v = f'{ {1: 2}[1] } {{literal}} {x:>{w}}'\n", 0),
        ("u = f'{ {1: 2}[1] } {len(\"a\\\\b\")}'\n", 1),
        ('t = f"{f"{x}"}"\n', 1),
        ("s = f'{f\"a\\\\n{x}\"}'\n", 1),
        ('r = rf"{x!r:\\>4}"\n', 0),
    ]
    failed = 0
    for text, wanted in cases:
        got = len(findings_of(text, "case"))
        if (got > 0) != (wanted > 0):
            print(f"FAIL {text!r}: {got} findings, wanted {wanted}")
            failed += 1
    print("check_python_grammar: self-test " + ("failed" if failed else "ok"))
    return 1 if failed else 0


def main() -> int:
    if len(sys.argv) == 2 and sys.argv[1] == "--self-test":
        return self_test()
    if len(sys.argv) != 2:
        print("usage: check_python_grammar.py <root> | --self-test")
        return 2
    root = pathlib.Path(sys.argv[1])
    found: list[str] = []
    files = tracked(root)
    for path in files:
        found += findings_of(path.read_text(encoding="utf-8"), path.relative_to(root).as_posix())
    for line in found:
        print(line)
    print(f"check_python_grammar: {len(files)} files, {len(found)} findings")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
