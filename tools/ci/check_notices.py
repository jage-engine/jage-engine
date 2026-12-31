#!/usr/bin/env python3
"""Every licence text of a notices file ends where its source ends: the licence file, or the comment a source file opens with
(manual 01, "Third-party notices").
Usage: check_notices.py <notice-sources.txt> <THIRD_PARTY_NOTICES.txt>...    the table of the build tree, and the engine's or a built game's notices
       check_notices.py --self-test"""
import pathlib, re, sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402

RULE = "=" * 80
ENTRY = re.compile(rf"^{RULE}\n([^\n]+)\nLicence: [^\n]*\nSource: [^\n]*\nUsed in: [^\n]*\n(?:On screen: [^\n]*\n)?{RULE}\n\n", re.M)


def read(path):
    """a text byte for byte, whatever its encoding, with one kind of line end"""
    return pathlib.Path(path).read_bytes().decode("latin-1").replace("\r\n", "\n")


def opening_comment(text):
    """the comment a source file opens with: /* */, or lines of // with empty ones between them"""
    if text.startswith("/*"):
        return text[:text.index("*/") + 2]
    lines = []
    for line in text.split("\n"):
        if line and (not line.startswith("//") or line.startswith("///")):
            break
        lines.append(line)
    return "\n".join(lines).rstrip("\n")


def part_of(text, at, source):
    """(end of the part of `text` that begins at `at` and reaches the end of `source`, None), or (None, the first line of `source` it lacks)"""
    first = text[at:].split("\n", 1)[0]
    begin = 0 if source.startswith(first) else source.find("\n" + first) + 1 or source.find(first)
    if begin < 0:
        return None, source.split("\n", 1)[0]
    lines, held = source[begin:].split("\n"), text[at:].split("\n")
    for n, line in enumerate(lines):
        if n >= len(held) or held[n] != line:
            return None, line
    return at + len(source) - begin, None


def check(table, notices):
    """what is wrong with the texts of one notices file"""
    files = {row.split("\t")[0]: row.split("\t")[1:] for row in read(table).split("\n") if row}
    text = read(notices)
    entries = list(ENTRY.finditer(text))
    findings = [] if entries else [f"{notices}: no entry"]
    for n, entry in enumerate(entries):
        name = max((f for f in files if entry[1].startswith(f + " ")), key=len, default=None)
        if name is None:
            findings.append(f"{notices}: no row of {table} names the files of {entry[1]}")
            continue
        body = text[entry.end():entries[n + 1].start() if n + 1 < len(entries) else len(text)]
        at = 0
        for file in files[name]:
            whole = read(file)
            end, lacks = part_of(body, at, whole)
            if end is None and (comment := opening_comment(whole)):
                end, lacks = part_of(body, at, comment)
            if end is None:
                findings.append(f"{notices}: the text of {entry[1]} does not reach the end of {file}, it lacks: {lacks}")
                break
            at = end + 1
    return findings


def self_test():
    with temp_dir("check-notices") as root:
        root = pathlib.Path(root)
        made = {"a.txt": "A licence\n\nIts last line.\n", "b.h": "// Head\n\n// B licence\n// last line\n#pragma once\n// code\n", "c.c": "/*\n * C licence\n */\nint x;\n"}
        for name, source in made.items():
            (root / name).write_text(source, encoding="utf-8")
        (root / "table").write_text("".join(f"{n}\t" + "\t".join(str(root / f) for f in fs) + "\n" for n, fs in (("A", ["a.txt", "c.c"]), ("A b", ["b.h"]))), encoding="utf-8")

        def notices(a, b):
            return "Heading\n\n" + "".join(f"{RULE}\n{n} 1\nLicence: X\nSource: u\nUsed in: every build\n{RULE}\n\n{t}\n" for n, t in (("A", a), ("A b", b)))

        a, b = made["a.txt"] + "\n/*\n * C licence\n */\n", "B licence\n// last line\n"
        for case, text, lacking in (("whole", notices(a, b) + "\nRoad survey sources\nx\n", []),
                                    ("a header cut a line early", notices(a, "B licence\n"), ["// last line"]),
                                    ("the first of two files cut", notices(a.replace("Its last line.\n", ""), b), ["Its last line."]),
                                    ("a second file that is missing", notices(made["a.txt"], b), ["/*"])):
            (root / "notices").write_text(text, encoding="utf-8")
            found = [f.rsplit("it lacks: ", 1)[-1] for f in check(root / "table", root / "notices")]
            if found != lacking:
                print(f"check_notices --self-test: {case}: {found} instead of {lacking}")
                return 1
    print("check_notices --self-test: ok")
    return 0


def main(argv):
    if argv == ["--self-test"]:
        return self_test()
    if len(argv) < 2:
        print(__doc__, file=sys.stderr)
        return 2
    findings = [f for notices in argv[1:] for f in check(argv[0], notices)]
    print("\n".join(findings) if findings else f"check_notices: every text of {', '.join(argv[1:])} is whole")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
