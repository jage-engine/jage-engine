#!/usr/bin/env python3
"""Precision gate (manual 02, "Floating point" and "Time").

Fails on the textual patterns of the precision audit that have no legitimate use left in engine and CLI code:
  lround          std::lround, llround, lrint, llrint (and their f/l forms): unspecified for NaN and values out of range,
                  so x86 and ARM return different integers; use core::saturate_cast<T>(std::round(x)) or std::nearbyint
  int_of_rounding a static_cast to an integer type of floor, ceil, round, trunc, rint or nearbyint: undefined behaviour
                  for NaN and values out of range; use core::saturate_cast<T>
  shader_seconds  float seconds times a rate in a Slang file (_Time.y * k, time * rate): the product steps by the float's
                  spacing of the seconds; hand the shader a phase the CPU reduced in double (manual 07, "Shader clocks")
  float_clock     a float named like a clock (time, seconds, elapsed, clock, phase, age) that the same subsystem advances
                  with += : it drifts and stalls as it grows; keep it in double, or as whole units plus a fraction
Tests, third-party code, build trees (a folder named build that holds a CMakeCache.txt; engine/build is a subsystem and is scanned) and generated files are not scanned.

Allow-list: tools/gates/precision_allow.txt, one entry per line, `<path> <rule> <text of the line> -- <reason>`. The text
is a substring of the flagged line; an entry without a reason, or one that matches nothing, is a finding itself.

usage: precision_policy.py [--root <tree>] [<file or folder> ...]  check the tree (default: this repository), or only what is named
       precision_policy.py --self-test  prove that the gate flags each pattern and honours a reasoned entry
Exit 1 on any finding, 2 on a tree that holds no file the gate reads."""
import contextlib, io, pathlib, re, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "ci"))
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import gate_args  # noqa: E402
from test_temp import temp_dir  # noqa: E402

CODE_SUFFIXES = {".cpp", ".hpp", ".h", ".mm", ".inl"}
SCANNED_DIRS = ("engine", "cli")
SKIPPED_PARTS = {"tests", "third_party", "_deps"}
ALLOW_FILE = "tools/gates/precision_allow.txt"

INT_TYPES = r"(?:std::)?(?:u?int(?:8|16|32|64)_t|int|long|long long|unsigned|unsigned int|unsigned long|short|unsigned short|size_t|ptrdiff_t)"
RULES_CODE = {
    "lround": re.compile(r"\bstd::(?:l|ll)(?:round|rint)[fl]?\b|(?<![\w:.>])(?:l|ll)(?:round|rint)[fl]?\s*\("),
    "int_of_rounding": re.compile(r"static_cast<\s*" + INT_TYPES + r"\s*>\(\s*(?:std::)?(?:floor|ceil|round|trunc|rint|nearbyint)[fl]?\s*\("),
}
SHADER_SECONDS = re.compile(
    r"_Time\.[yzw]\s*\*|\*\s*_Time\.[yzw]\b|"
    r"\b(?:\w+\.)*(?!\w*(?:delta|Delta|_dt)\w*\b)\w*(?:[Tt]ime|[Ss]econds)\s*\*\s*[\w(]|"
    r"\*\s*(?:\w+\.)*(?!\w*(?:delta|Delta|_dt)\w*\b)\w*(?:[Tt]ime|[Ss]econds)\b(?!\s*\()")
CLOCK_NAME = r"\w*(?:time|seconds|elapsed|clock|phase|age)\w*"
FLOAT_DECL = re.compile(r"\bfloat\s+([^;(){}]*)")
DOUBLE_DECL = re.compile(r"\b(?:double|std::u?int64_t|std::u?int32_t|int|bool)\s+([^;(){}]*)")
ADVANCE = re.compile(r"(?:^|[^\w.>])((?:\w+(?:\.|->))*)(" + CLOCK_NAME + r")\s*\+=\s*[^;]+;", re.I)


def strip_comment(line):
    i = line.find("//")
    return line if i < 0 else line[:i]


def names(decl_regex, text):
    out = set()
    for m in decl_regex.finditer(text):
        for part in m.group(1).split(","):
            n = re.match(r"\s*(\w+)\s*(?:=|$|\{|\[)", part)
            if n:
                out.add(n.group(1))
    return out


def in_build_tree(root, rel):
    """True when a folder named build on rel's way holds a CMakeCache.txt: engine/build is a subsystem and is read."""
    return any(part == "build" and (root.joinpath(*rel.parts[:i + 1]) / "CMakeCache.txt").exists() for i, part in enumerate(rel.parts[:-1]))


def scanned(root):
    for top in SCANNED_DIRS:
        base = root / top
        if not base.is_dir():
            continue
        for p in sorted(base.rglob("*")):
            rel = p.relative_to(root)
            if p.is_file() and not SKIPPED_PARTS.intersection(rel.parts) and not in_build_tree(root, rel) and ".g." not in p.name:
                yield p, rel.as_posix()


def subsystem(rel):
    parts = rel.split("/")
    return "/".join(parts[:2]) if parts[0] == "engine" and len(parts) > 2 else parts[0]


def raw_findings(root):
    files = [(p, rel, p.read_text(encoding="utf-8", errors="replace")) for p, rel in scanned(root)
             if p.suffix in CODE_SUFFIXES or p.suffix == ".slang"]
    floats, others = {}, {}
    for p, rel, text in files:
        if p.suffix in CODE_SUFFIXES:
            body = "\n".join(strip_comment(l) for l in text.splitlines())
            floats.setdefault(subsystem(rel), set()).update(names(FLOAT_DECL, body))
            others.setdefault(subsystem(rel), set()).update(names(DOUBLE_DECL, body))
    out = []
    for p, rel, text in files:
        sub = subsystem(rel)
        clocks = {n for n in floats.get(sub, set()) - others.get(sub, set()) if re.fullmatch(CLOCK_NAME, n, re.I)}
        for no, line in enumerate(text.splitlines(), 1):
            code = strip_comment(line)
            if p.suffix == ".slang":
                if SHADER_SECONDS.search(code):
                    out.append((rel, no, "shader_seconds", line.strip()))
                continue
            for rule, rx in RULES_CODE.items():
                if rx.search(code):
                    out.append((rel, no, rule, line.strip()))
            for m in ADVANCE.finditer(code):
                if m.group(2) in clocks:
                    out.append((rel, no, "float_clock", line.strip()))
    return out


def read_allow(root):
    entries, problems = [], []
    path = root / ALLOW_FILE
    if not path.is_file():
        return entries, problems
    for no, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        head, sep, reason = line.partition(" -- ")
        bits = head.split(" ", 2)
        if not sep or not reason.strip() or len(bits) < 3:
            problems.append(f"{ALLOW_FILE}:{no}: an entry is `<path> <rule> <text> -- <reason>`; this one has no reason or no text")
            continue
        entries.append({"path": bits[0], "rule": bits[1], "text": bits[2].strip(), "line": no, "used": False})
    return entries, problems


def check(root):
    entries, problems = read_allow(root)
    findings = list(problems)
    for rel, no, rule, text in raw_findings(root):
        hit = next((e for e in entries if e["path"] == rel and e["rule"] == rule and e["text"] in text), None)
        if hit is not None:
            hit["used"] = True
            continue
        findings.append(f"{rel}:{no}: {rule}: {text[:160]}")
    for e in entries:
        if not e["used"]:
            findings.append(f"{ALLOW_FILE}:{e['line']}: the entry matches no line any more: {e['path']} {e['rule']} {e['text']}")
    return findings


def self_test():
    ok = True
    with temp_dir("precision-policy") as tmp:
        root = pathlib.Path(tmp)
        (root / "engine/x/src").mkdir(parents=True)
        (root / "engine/x/shaders").mkdir(parents=True)
        (root / "engine/x/tests").mkdir(parents=True)
        (root / "tools/gates").mkdir(parents=True)
        (root / "engine/build/src").mkdir(parents=True)
        (root / "cli/build").mkdir(parents=True)
        (root / "cli/build/CMakeCache.txt").write_text("x\n", encoding="utf-8")
        (root / "engine/build/src/b.cpp").write_text("long g(double v) { return std::lround(v); }\n", encoding="utf-8")
        (root / "cli/build/gen.cpp").write_text("long h(double v) { return std::lround(v); }\n", encoding="utf-8")
        (root / "engine/x/src/a.cpp").write_text(
            "long a(double v) { return std::lround(v); }\n"
            "int b(float v) { return static_cast<int>(std::floor(v)); }\n"
            "struct C { float time = 0; double seconds = 0; };\n"
            "void d(C& c, float dt) { c.time += dt; c.seconds += dt; }\n"
            "int e(float v) { return core::saturate_cast<int>(std::floor(v)); }\n"
            "long f(double v) { return std::lround(v); }\n", encoding="utf-8")
        (root / "engine/x/shaders/s.slang").write_text("float w = sin(_Time.y * 3.0);\nfloat k = phase * 2.0 + delta_time * 4.0;\nfloat q = 2.0 * gPush.time;\n", encoding="utf-8")
        (root / "engine/x/tests/t.cpp").write_text("long t(double v) { return std::lround(v); }\n", encoding="utf-8")

        def expect(label, got, want):
            nonlocal ok
            if sorted(got) != sorted(want):
                print(f"self-test failed: {label}: got {sorted(got)}")
                ok = False

        allow = root / ALLOW_FILE
        allow.write_text("engine/x/src/a.cpp lround long f(double v) -- a reasoned entry\n", encoding="utf-8")
        found = check(root)
        expect("one of each pattern, the allowed line, the tests and a build tree skipped, the engine/build subsystem read",
               [f.split(": ")[1] for f in found],
               ["lround", "int_of_rounding", "float_clock", "shader_seconds", "shader_seconds", "lround"])
        allow.write_text("engine/x/src/a.cpp lround long f(double v)\n", encoding="utf-8")
        expect("an entry without a reason", [f for f in check(root) if "has no reason" in f], [check(root)[0]])
        allow.write_text("engine/x/src/a.cpp lround long f(double v) -- reason\nengine/x/src/a.cpp lround gone -- stale\n", encoding="utf-8")
        expect("a stale entry", [1 for f in check(root) if "matches no line" in f], [1])

        def run(*argv):
            out = io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                try:
                    code = main(list(argv))
                except SystemExit as e:
                    code = e.code
            return [f"{code} {sum('.cpp:' in l or '.slang:' in l for l in out.getvalue().splitlines())}"]

        (root / "empty").mkdir()
        expect("a tree named with --root", run("--root", str(root)), ["1 6"])
        expect("one file of it", run("--root", str(root), str(root / "engine/build/src/b.cpp")), ["1 1"])
        expect("a tree without a source", run("--root", str(root / "empty")), ["2 0"])
        expect("a tree that does not exist", run("--root", str(root / "none")), ["2 0"])
    print("precision_policy self-test " + ("passed" if ok else "FAILED"))
    return ok


def main(argv):
    if "--self-test" in argv:
        return 0 if self_test() else 1
    root, only = gate_args.parse(argv, pathlib.Path(__file__).resolve().parents[2])
    if next(scanned(root), None) is None:
        print(f"precision_policy: no file to check below {root} (read: {', '.join(SCANNED_DIRS)})", file=sys.stderr)
        return 2
    findings = gate_args.keep(check(root), only)
    for f in findings:
        print(f"precision_policy: {f}")
    print(f"precision_policy: {len(findings)} finding(s)" if findings else "precision_policy: clean")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
