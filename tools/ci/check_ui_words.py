#!/usr/bin/env python3
"""Every attribute the engine reads from markup is a row of the UI's vocabulary (manual 13, "The words of a screen").

Scans the .cpp, .hpp and .cs files below the folders for an attribute read by its written name and compares it with the names of the table kAttributes: a name
without a row is a finding, since the schema, the reference and `jage ui check` would call it unknown. A name that begins with data- is free.
Usage: check_ui_words.py <vocabulary.cpp> <folder>... | --self-test. Exit 1 and one line per finding."""
import pathlib
import re
import sys

ROW = re.compile(r'^    \{"([a-z][a-z0-9-]*)", [^\n]*\bAttributeKind::', re.M)
READ = re.compile(r'(?:\b(?:has_)?attribute|\bnumber_attribute|\battributes(?:\(\)|_)?\s*\.\s*(?:find|contains|at|count)|\bGetAttribute|\bHasAttribute)\(\s*(?:\w+,\s*)?"([a-z][a-z0-9-]*)"')


def names_of(table):
    return set(ROW.findall(table))


def findings_of(known, name, text):
    return [f"{name}:{text.count(chr(10), 0, m.start()) + 1}: the attribute {m[1]} has no row in the vocabulary"
            for m in READ.finditer(text) if m[1] not in known and not m[1].startswith("data-")]


def self_test():
    known = names_of('constexpr AttributeInfo kAttributes[] = {\n    {"name", "", AttributeKind::Name, {}, "x"},\n    {"wheel-step", kS, AttributeKind::Number, {}, "x"},\n};\n')
    bad = []
    if known != {"name", "wheel-step"}:
        bad.append(f"the rows read are {sorted(known)}")
    for text, wanted in (('e.attribute("name")', 0), ('e.attribute("nam")', 1), ('\nattributes().find("glow")', 1), ('attributes_.contains("glow")', 1), ('GetAttribute("data-mine")', 0),
                         ('number_attribute(e, "wheel-stp")', 1), ('x.find("glow")', 0)):
        found = findings_of(known, "a.cpp", text)
        if len(found) != wanted or (text.startswith("\n") and not found[0].startswith("a.cpp:2: ")):
            bad.append(f"{text!r} gives {found}")
    print("\n".join(bad) or "check_ui_words: the self test holds")
    return 1 if bad else 0


def main(args):
    if args == ["--self-test"]:
        return self_test()
    if len(args) < 2:
        print(__doc__)
        return 2
    known = names_of(pathlib.Path(args[0]).read_text(encoding="utf-8"))
    files = [f for folder in args[1:] for f in sorted(pathlib.Path(folder).rglob("*")) if f.suffix in (".cpp", ".hpp", ".cs") and f.is_file()]
    findings = [line for f in files for line in findings_of(known, f.as_posix(), f.read_text(encoding="utf-8"))]
    if len(known) < 50 or len(files) < 50:
        findings.append(f"read only {len(known)} rows and {len(files)} files")
    print("\n".join(findings) or f"check_ui_words: {len(files)} files read by {len(known)} rows")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
