#!/usr/bin/env python3
"""platform.java_shell_kinds: every JNI lookup of a shell method asks for the kind the shell declares (manual 04, "Java calls").

usage: java_shell_kinds.py <repository root>
Reads the methods each shell class in engine/build/android declares at class level, static or not, and every lookup of a
method by name in the engine's sources: jv::find_member with MemberKind::Method or StaticMethod, JNI GetMethodID or
GetStaticMethodID. A lookup names its shell through a "io.jage.shell.<Class>" in the same file; methods of the
activity reach JageActivity. A static method asked as an instance method, or the reverse, fails here, as it fails on a device."""
import pathlib, re, sys

SHELLS = "engine/build/android"
PACKAGE = re.compile(r'"io\.jage\.shell\.(\w+)"')
FIND_MEMBER = re.compile(r'find_member\(\s*[^,]+,\s*(?:\w+::)*MemberKind::(Method|StaticMethod)\s*,\s*"(\w+)"\s*,\s*"([^"]*)"')
JNI = re.compile(r'\b(GetMethodID|GetStaticMethodID)\(\s*[^,]+,\s*"(\w+)"\s*,\s*"([^"]*)"')
METHOD = re.compile(r'^\s*((?:(?:public|protected|private|static|final|synchronized|native|abstract)\s+)*)[\w<>\[\].,? ]+?\s+(\w+)\s*\(')


def strip(source):
    """Java source with comments, strings and character literals blanked, line breaks kept."""
    out, i, n = [], 0, len(source)
    while i < n:
        two = source[i:i + 2]
        if two == "//":
            j = source.find("\n", i)
            i = n if j < 0 else j
        elif two == "/*":
            j = source.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("\n" * source.count("\n", i, j))
            i = j
        elif source[i] in "\"'":
            q, j = source[i], i + 1
            while j < n and source[j] != q:
                j += 2 if source[j] == "\\" else 1
            out.append(q + q)
            i = j + 1
        else:
            out.append(source[i])
            i += 1
    return "".join(out)


def shell_methods(path):
    """{name: {True, False}}: the static flags of the methods declared directly in the file's top-level class."""
    methods, depth = {}, 0
    for line in strip(path.read_text(encoding="utf-8")).splitlines():
        if depth == 1:
            m = METHOD.match(line)
            if m and m.group(2) not in ("if", "for", "while", "switch", "catch", "return", "new", "synchronized"):
                methods.setdefault(m.group(2), set()).add("static" in m.group(1).split())
        depth += line.count("{") - line.count("}")
    return methods


def check(root):
    shells = {p.stem: shell_methods(p) for p in sorted((root / SHELLS).glob("*.java"))}
    findings, checked = [], 0
    for source in sorted((root / "engine").rglob("*")):
        if source.suffix not in (".cpp", ".mm", ".c", ".hpp", ".h") or "tests" in source.relative_to(root).parts:
            continue
        text = source.read_text(encoding="utf-8", errors="replace")
        lookups = [(m.group(1) == "StaticMethod", m.group(2), m.start()) for m in FIND_MEMBER.finditer(text)]
        lookups += [(m.group(1) == "GetStaticMethodID", m.group(2), m.start()) for m in JNI.finditer(text)]
        if not lookups:
            continue
        named = [c for c in PACKAGE.findall(text) if c in shells] + ["JageActivity"]
        for wants_static, name, at in lookups:
            owner = next((c for c in named if name in shells.get(c, {})), None)
            if owner is None:
                if name.startswith("jage"):
                    findings.append(f"{source.relative_to(root)}:{text.count(chr(10), 0, at) + 1}: {name} is declared by no shell in {SHELLS}")
                continue
            checked += 1
            declared = shells[owner][name]
            if wants_static not in declared:
                asked = "a static method" if wants_static else "an instance method"
                found = "static" if True in declared else "an instance method"
                findings.append(f"{source.relative_to(root)}:{text.count(chr(10), 0, at) + 1}: {owner}.{name} is looked up as {asked}, "
                                f"the shell declares it {found}")
    return findings, checked


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    findings, checked = check(pathlib.Path(sys.argv[1]))
    for f in findings:
        print(f)
    if checked == 0:
        print("java_shell_kinds: no lookup of a shell method found; the patterns no longer match the sources")
        return 1
    print(f"java_shell_kinds: {checked} lookups of shell methods, {len(findings)} wrong")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
