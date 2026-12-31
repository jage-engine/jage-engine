#!/usr/bin/env python3
"""A view into a temporary does not compile: the fixture's cases against the real spline header with curve.cpp's flags (manual 02, "Views into temporaries").
Usage: check_lifetimebound.py <build-dir> <fixture.cpp>. Exit 1 and the compiler output of every failed expectation otherwise.
check_lifetimebound.py --self-test pins the command lines built from CMake's clang-cl and clang entries, with no compiler."""
import json, os, pathlib, re, shlex, subprocess, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402


def split(command, directory):
    if os.name == "nt":
        args = [a[1:-1] if len(a) > 1 and a[0] == a[-1] == '"' else a for a in shlex.split(command, posix=False)]
    else:
        args = shlex.split(command)
    out = []
    for a in args:
        if a.startswith("@"):  # a response file
            out += split(pathlib.Path(directory, a[1:]).read_text(encoding="utf-8"), directory)
        else:
            out.append(a)
    return out


def compiler_and_flags(args, source_file, windows):
    """The compiler, whether it is clang-cl, and curve.cpp's options without its output, dependency and source arguments."""
    while args and re.fullmatch(r"(ccache|sccache|cmake)(\.exe)?", pathlib.PurePath(args[0].replace("\\", "/")).name.lower()):
        args = args[1:]
        while args and "clang" not in pathlib.PurePath(args[0].replace("\\", "/")).name.lower():
            args = args[1:]
    cl = pathlib.PurePath(args[0].replace("\\", "/")).name.lower().startswith("clang-cl")
    source = pathlib.PurePath(source_file.replace("\\", "/")).name
    takes_value = ("-o",) if cl else ("-o", "-MF", "-MT", "-MQ")  # clang-cl's -MT and -MD name the runtime library and take no value
    flags, skip = [], False
    for a in args[1:]:
        if skip:
            skip = False
            continue
        if a in takes_value:
            skip = True
            continue
        if a in ("--", "-c", "/c", "-MMD", "/FS", "-FS", "/showIncludes", "-showIncludes") or (a == "-MD" and not cl) or re.match(r"[/-](Fo|Fd)", a):  # CMake ends clang-cl's options with -- before the source
            continue
        if pathlib.PurePath(a.replace("\\", "/")).name == source:
            continue
        if windows and '"' in a:  # a quoted define (JAGE_PROFILE_NAME); the fixture needs none
            continue
        flags.append(a)
    return args[0], cl, flags


STANDARD = re.compile(r"[/-](std:|clang:-std=)")


def command(compiler, cl, flags, extra, source, standard=None):
    """One syntax-only compile: every option before the --, the source alone after it. A standard replaces the entry's own, which clang-cl would call unused."""
    if standard:
        flags = [f for f in flags if not (STANDARD.match(f) if cl else f.startswith("-std="))]
        extra = [f"/std:{standard}" if cl else f"-std={standard}", *extra]
    return [compiler, *flags, "/Zs" if cl else "-fsyntax-only", *extra, "--", str(source)]


def self_test():
    cases = {
        "clang-cl": ("C:/LLVM/bin/clang-cl.exe /nologo -TP -DJAGE_PROFILE_editor=1 /EHsc -MD -clang:-std=c++23 -Wdangling -Werror "
                     "/FoW:/b/curve.cpp.obj /FdW:/b/ /FS -c -- W:/repo/engine/spline/src/curve.cpp", True),
        "clang-cl, static runtime": ("C:/LLVM/bin/clang-cl.exe /nologo -TP -MT -Wdangling -c -- W:/repo/engine/spline/src/curve.cpp", True),
        "clang": ("/usr/bin/clang++ -DJAGE_PROFILE_editor=1 -std=c++23 -Wdangling -Werror -MD -MT engine/spline/curve.o -MF curve.o.d "
                  "-o engine/spline/curve.o -c /repo/engine/spline/src/curve.cpp", False),
    }
    bad = 0
    for name, (line, want_cl) in cases.items():
        compiler, cl, flags = compiler_and_flags(shlex.split(line), "/repo/engine/spline/src/curve.cpp", False)
        cmd = command(compiler, cl, flags, ["-DJAGE_FIXTURE_CASE=1"], "fixture.cpp")
        after = cmd[cmd.index("--") + 1:]
        problems = []
        if cl != want_cl:
            problems.append(f"read as {'clang-cl' if cl else 'a GNU driver'}")
        if after != ["fixture.cpp"] or cmd.count("--") != 1:
            problems.append(f"after -- comes {after}")
        if any(x.endswith("curve.cpp") or x.endswith(".o") or x.endswith(".obj") or x.endswith(".d") for x in cmd[1:]):
            problems.append("curve.cpp's source or outputs are left in")
        if want_cl and "-MD" not in flags and "-MD" in line:
            problems.append("clang-cl's -MD runtime flag was dropped")
        if want_cl and "-MT" in line and ("-MT" not in flags or "-Wdangling" not in flags):
            problems.append("clang-cl's -MT took the next option with it")
        older = command(compiler, cl, flags, [], "fixture.cpp", "c++20")
        if [x for x in older if STANDARD.match(x) or x.startswith("-std=")] != ["/std:c++20" if cl else "-std=c++20"]:
            problems.append(f"the C++20 compile names its standard as {[x for x in older if 'std' in x]}")
        print(f"{'FAILED' if problems else 'ok'}: {name}: {' '.join(cmd)}" + (f" ({'; '.join(problems)})" if problems else ""))
        bad += bool(problems)
    return 1 if bad else 0


if len(sys.argv) > 1 and sys.argv[1] == "--self-test":
    sys.exit(self_test())

build = pathlib.Path(sys.argv[1]).resolve()
fixture = pathlib.Path(sys.argv[2]).resolve()
entries = json.loads((build / "compile_commands.json").read_text(encoding="utf-8"))
entry = next((e for e in entries if pathlib.PurePath(e["file"].replace("\\", "/")).as_posix().endswith("engine/spline/src/curve.cpp")), None)
if entry is None:
    print(f"{build}/compile_commands.json: no entry for engine/spline/src/curve.cpp")
    sys.exit(1)
compiler, cl, flags = compiler_and_flags(entry.get("arguments") or split(entry["command"], entry["directory"]), entry["file"], os.name == "nt")
text = fixture.read_text(encoding="utf-8").splitlines()
line_of = {tag: n for n, l in enumerate(text, 1) for tag in ("range-for", "kept view") if f"JAGE_FIXTURE_LINE {tag}" in l}


def compile_case(case, extra, standard=None):
    cmd = command(compiler, cl, flags, [*extra, f"-DJAGE_FIXTURE_CASE={case}"], fixture, standard)
    p = subprocess.run(cmd, cwd=entry["directory"], capture_output=True, text=True)
    return p.returncode, p.stdout + p.stderr, cmd


def p2718():
    with temp_dir("check-lifetimebound") as tmp:
        probe = pathlib.Path(tmp, "p2718.cpp")
        probe.write_text("#if __cpp_range_based_for >= 202211L\n#error P2718\n#endif\n", encoding="utf-8")
        p = subprocess.run(command(compiler, cl, flags, [], probe), cwd=entry["directory"], capture_output=True, text=True)
        return "P2718" in p.stdout + p.stderr


findings = []


def expect_dangling(label, case, extra, tag, standard=None):
    code, out, cmd = compile_case(case, extra, standard)
    where = re.compile(re.escape(fixture.name) + r"[:(]" + str(line_of[tag]) + r"\b")
    ok = code != 0 and "-Wdangling" in out and any(where.search(l) and "error" in l for l in out.splitlines())
    print(f"{'ok' if ok else 'FAILED'}: {label}: exit {code}")
    if not ok:
        findings.append(f"{label}: expected a -Wdangling error at {fixture.name}:{line_of[tag]}\n  {' '.join(cmd)}\n{out}")
    else:
        print("  " + next(l for l in out.splitlines() if where.search(l)))


def expect_clean(label, case, extra, standard=None):
    code, out, cmd = compile_case(case, extra, standard)
    print(f"{'ok' if code == 0 else 'FAILED'}: {label}: exit {code}")
    if code != 0:
        findings.append(f"{label}: expected a clean compile\n  {' '.join(cmd)}\n{out}")


extended = p2718()
print(f"compiler {compiler}, the build's standard {'extends' if extended else 'does not extend'} range-for temporaries (P2718)")
expect_dangling("range-for over a temporary Curve, C++20 lifetime rules", 1, [], "range-for", "c++20")
expect_clean("the same range-for with JAGE_LIFETIMEBOUND emptied", 1, ["-DJAGE_FIXTURE_UNANNOTATED=1"], "c++20")
if extended:
    expect_clean("range-for over a temporary Curve, the build's standard with P2718", 1, [])
else:
    expect_dangling("range-for over a temporary Curve, the build's standard without P2718", 1, [], "range-for")
expect_dangling("a span kept from a temporary Curve, the build's standard", 2, [], "kept view")
expect_clean("the Curve named first, the build's standard", 0, [])
expect_clean("the Curve named first, C++20 lifetime rules", 0, [], "c++20")
for f in findings:
    print(f)
sys.exit(1 if findings else 0)
