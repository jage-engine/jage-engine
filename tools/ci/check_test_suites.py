#!/usr/bin/env python3
r"""Every JAGE_TEST of a test executable runs in some ctest entry (manual 01, "Test suites").
The sources of each target come from the build's build.ninja (the object edges under CMakeFiles/<target>.dir/), with the compile
definitions of each object; a JAGE_TEST inside an #if the build does not compile is left out. The entries come from the
add_test lines of the build's CTestTestfile.cmake files: an entry runs a target when its command names the target's executable, as the command itself or as
an argument of a wrapper, and the arguments after it select as jage::test::run does: none runs every test, a suite runs the suite,
<suite>.<name> one test. A script that gets the executable alone runs what it likes, so such an entry counts for no suite; cmake -E env
passes it on. A suite another test of the same executable starts as a child, named child or ..._child and a literal of an
`...args[] = {...}` array in the target's sources, runs through that test. A test no entry runs is a finding, named by file, line,
target and suite.
Usage: check_test_suites.py <repository root> <build directory> | --self-test. Exit 1 and one line per finding otherwise."""
from __future__ import annotations
import collections
import json
import os
import pathlib
import re
import sys

SYSTEM_MACROS = {
    "Darwin": {"__APPLE__": "1"},
    "iOS": {"__APPLE__": "1"},
    "Linux": {"__linux__": "1"},
    "Android": {"__linux__": "1", "__ANDROID__": "1"},
    "Windows": {"_WIN32": "1", "_MSC_VER": "1"},
}
# suites whose only entry a configure condition registers: target -> suite -> where and when
CONDITIONAL = {
    "jage_assets_tests": {"export_blender_input": "tools/blender/CMakeLists.txt, where Blender is on the PATH (CI requires it)"},
}
_TEST_RE = re.compile(r"^[ \t]*JAGE_TEST\([ \t]*(\w+)[ \t]*,[ \t]*(\w+)[ \t]*\)", re.M)
_CHILD_ARGS_RE = re.compile(r"\w*args\[\]\s*=\s*\{([^}]*)\}")
_LITERAL_RE = re.compile(r'"([A-Za-z_]\w*(?:\.\w+)?)"')
_OBJECT_RE = re.compile(r"CMakeFiles[/\\]([^/\\]+)\.dir[/\\].*\.(?:o|obj)$")
_DIRECTIVE_RE = re.compile(r"^\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)$")


def ninja_split(text):
    """the words of a ninja build line, its escapes resolved"""
    words, word, i = [], "", 0
    while i < len(text):
        c = text[i]
        if c == "$" and i + 1 < len(text):
            word += text[i + 1] if text[i + 1] in " :$" else c + text[i + 1]
            i += 2
            continue
        if c == " ":
            if word:
                words.append(word)
            word = ""
        else:
            word += c
        i += 1
    if word:
        words.append(word)
    return words


def read_ninja(text):
    """{target: [(source, {macro: value})]} from the object edges of a build.ninja"""
    targets = collections.defaultdict(list)
    current = None
    for line in text.splitlines():
        if line.startswith("build "):
            current = None
            words = ninja_split(line[len("build "):])
            if len(words) >= 3 and words[0].endswith(":"):
                m = _OBJECT_RE.search(words[0][:-1])
                if m:
                    current = {}
                    targets[m.group(1)].append((words[2], current))
        elif current is not None and line.startswith("  ") and "=" in line:
            key, value = line.strip().split("=", 1)
            if key.strip() in ("DEFINES", "FLAGS"):
                for word in ninja_split(value.strip()):
                    if word.startswith(("-D", "/D")) and len(word) > 2:
                        name, _, val = word[2:].partition("=")
                        current[name] = val if val else "1"
        elif not line.startswith(" "):
            current = None
    return targets


def _evaluate(expression, macros):
    """an #if expression over defined(), !, &&, ||, ==, !=, parentheses, numbers and macros; None if it is beyond that"""
    tokens = re.findall(r"defined|\w+|&&|\|\||==|!=|!|\(|\)|\S", expression.split("//")[0])
    pos = 0

    def peek():
        return tokens[pos] if pos < len(tokens) else None

    def take():
        nonlocal pos
        pos += 1
        return tokens[pos - 1]

    def primary():
        t = take()
        if t == "!":
            return int(not primary())
        if t == "(":
            v = disjunction()
            if take() != ")":
                raise ValueError
            return v
        if t == "defined":
            paren = peek() == "("
            if paren:
                take()
            name = take()
            if paren and take() != ")":
                raise ValueError
            return int(name in macros)
        if re.fullmatch(r"\d+[uUlL]*", t):
            return int(re.sub(r"[uUlL]", "", t))
        if re.fullmatch(r"[A-Za-z_]\w*", t):
            value = macros.get(t, "0")
            return int(value) if re.fullmatch(r"-?\d+", value) else 1
        raise ValueError

    def comparison():
        v = primary()
        while peek() in ("==", "!="):
            op, w = take(), primary()
            v = int(v == w) if op == "==" else int(v != w)
        return v

    def conjunction():
        v = comparison()
        while peek() == "&&":
            take()
            w = comparison()
            v = int(bool(v) and bool(w))
        return v

    def disjunction():
        v = conjunction()
        while peek() == "||":
            take()
            w = conjunction()
            v = int(bool(v) or bool(w))
        return v

    try:
        v = disjunction()
        return None if pos != len(tokens) else bool(v)
    except (ValueError, IndexError):
        return None


def compiled_tests(text, macros):
    """[(line, suite, name)] of the JAGE_TESTs the preprocessor keeps; an #if beyond _evaluate counts as kept"""
    kept = set()
    stack = []  # [outer active, a branch taken, this branch active]
    active = True
    for number, line in enumerate(text.splitlines(), 1):
        d = _DIRECTIVE_RE.match(line)
        if d:
            kind, rest = d.group(1), d.group(2).strip()
            if kind in ("if", "ifdef", "ifndef"):
                if kind == "if":
                    value = _evaluate(rest, macros)
                else:
                    name = rest.split()[0] if rest.split() else ""
                    value = (name in macros) == (kind == "ifdef")
                value = True if value is None else value
                stack.append([active, value, active and value])
            elif kind == "elif" and stack:
                value = _evaluate(rest, macros)
                value = True if value is None else value
                frame = stack[-1]
                frame[2] = frame[0] and not frame[1] and value
                frame[1] = frame[1] or value
            elif kind == "else" and stack:
                frame = stack[-1]
                frame[2] = frame[0] and not frame[1]
                frame[1] = True
            elif kind == "endif" and stack:
                stack.pop()
            active = stack[-1][2] if stack else True
            continue
        if active and "JAGE_TEST(" in line:
            m = _TEST_RE.match(line)
            if m:
                kept.add((number, m.group(1), m.group(2)))
    return sorted(kept)


def passes_on(wrapper):
    """whether the words before an executable only start it: nothing, or cmake -E env with its settings"""
    return not wrapper or wrapper[1:3] == ["-E", "env"]


def is_child(suite, literals):
    """a suite that another test starts; a suite's name in the arguments of some other program is no such start"""
    return suite in literals and (suite == "child" or suite.endswith("_child"))


def selects(args, suite, name):
    return not args or any(a == suite or a == f"{suite}.{name}" for a in args)


def check(root, ninja_dir, ninja_text, entries, system):
    """the findings for a build: its build.ninja text (paths relative to ninja_dir), its ctest entries [(name, command)], its CMAKE_SYSTEM_NAME"""
    findings = []
    platform = SYSTEM_MACROS.get(system, {})
    tests = {}  # target -> {(suite, name): (file, line)}
    children = collections.defaultdict(set)
    for target, objects in read_ninja(ninja_text).items():
        for source, defines in objects:
            path = pathlib.Path(source)
            if not path.is_absolute():
                path = pathlib.Path(ninja_dir) / path
            try:
                text = path.read_text(encoding="utf-8", errors="replace")
            except OSError:
                continue
            if "JAGE_TEST(" not in text:
                continue
            for line, suite, name in compiled_tests(text, {**platform, **defines}):
                try:
                    shown = path.resolve().relative_to(pathlib.Path(root).resolve()).as_posix()
                except ValueError:
                    shown = path.as_posix()
                tests.setdefault(target, {})[(suite, name)] = (shown, line)
            for block in _CHILD_ARGS_RE.findall(text):
                children[target].update(_LITERAL_RE.findall(block))
    if not tests:
        return ["check_test_suites: build.ninja names no target with a JAGE_TEST source"]
    reached = collections.defaultdict(set)
    for _, command in entries:
        for i, word in enumerate(command):
            target = re.sub(r"\.exe$", "", os.path.basename(word), flags=re.I)
            if target in tests:
                args = command[i + 1:]
                if not args and not passes_on(command[:i]):
                    continue
                reached[target].update(t for t in tests[target] if selects(args, *t))
    for target in sorted(tests):
        missing = collections.defaultdict(list)
        for (suite, name), where in sorted(tests[target].items()):
            if (suite, name) in reached[target] or is_child(suite, children[target]) or suite in CONDITIONAL.get(target, {}):
                continue
            missing[suite].append((name, where))
        for suite, names in sorted(missing.items()):
            whole = len(names) == sum(1 for s, _ in tests[target] if s == suite)
            file, line = names[0][1]
            if whole:
                findings.append(f"{file}:{line}: suite {suite} of {target} runs in no ctest entry (add_test ... COMMAND {target} {suite})")
            else:
                for name, (file, line) in names:
                    findings.append(f"{file}:{line}: test {suite}.{name} of {target} runs in no ctest entry")
    return findings


def cmake_arguments(text, pos):
    """the arguments of a command from just after its opening parenthesis, and the position after its closing one"""
    args = []
    while pos < len(text):
        c = text[pos]
        if c.isspace():
            pos += 1
        elif c == ")":
            return args, pos + 1
        elif c == '"':
            word, pos = "", pos + 1
            while pos < len(text) and text[pos] != '"':
                if text[pos] == "\\" and pos + 1 < len(text):
                    pos += 1
                    word += {"n": "\n", "t": "\t", "r": "\r"}.get(text[pos], text[pos])
                else:
                    word += text[pos]
                pos += 1
            args.append(word)
            pos += 1
        elif (m := re.match(r"\[(=*)\[", text[pos:])):
            end = text.find("]" + m.group(1) + "]", pos + len(m.group(0)))
            end = len(text) if end < 0 else end
            args.append(text[pos + len(m.group(0)):end])
            pos = end + len(m.group(0))
        else:
            m = re.match(r"[^\s)\"]+", text[pos:])
            args.append(m.group(0))
            pos += len(m.group(0))
    return args, pos


def ctest_entries(build):
    """[(name, command)] of the add_test lines of build's CTestTestfile.cmake and its subdirs(); ctest -N leaves out the command of an unbuilt executable"""
    entries, pending, seen = [], [pathlib.Path(build)], set()
    while pending:
        d = pending.pop()
        testfile = d / "CTestTestfile.cmake"
        if d in seen or not testfile.is_file():
            continue
        seen.add(d)
        text = testfile.read_text(encoding="utf-8", errors="replace")
        for m in re.finditer(r"^(add_test|subdirs)\(", text, re.M):
            args, _ = cmake_arguments(text, m.end())
            if m.group(1) == "subdirs":
                pending.extend(d / a for a in args)
            elif len(args) >= 2:
                entries.append((args[0], args[1:]))
    return entries


def build_system(ninja_dir):
    systems = set()
    for system_file in pathlib.Path(ninja_dir).glob("CMakeFiles/*/CMakeSystem.cmake"):
        systems.update(re.findall(r'^set\(CMAKE_SYSTEM_NAME "([^"]*)"\)', system_file.read_text(encoding="utf-8"), re.M))
    return systems.pop() if len(systems) == 1 else ""


def find_ninja(build):
    for d in [pathlib.Path(build).resolve(), *pathlib.Path(build).resolve().parents]:
        if (d / "build.ninja").is_file():
            return d
    return None


def self_test():
    failures = []
    script_dir = str(pathlib.Path(__file__).resolve().parent)
    if script_dir not in sys.path:
        sys.path.insert(0, script_dir)
    import test_temp  # type: ignore[import-not-found]
    with test_temp.temp_dir("check-test-suites") as tmp:
        src = pathlib.Path(tmp) / "src dir"
        src.mkdir()
        (src / "a.cpp").write_text(
            "JAGE_TEST(alpha, one) {}\n"
            "JAGE_TEST(beta, one) {}\n"
            "JAGE_TEST(gamma, one) {}\n"
            "JAGE_TEST(gamma, two) {}\n"
            "JAGE_TEST(parent, starts) { const std::string_view args[] = {\"kid_child\", \"verb\"}; }\n"
            "JAGE_TEST(kid_child, runs_as_child) {}\n"
            "JAGE_TEST(verb, of_another_program) {}\n"
            "#if defined(_WIN32)\nJAGE_TEST(win, only) {}\n#elif JAGE_FEATURE\nJAGE_TEST(feature, on) {}\n#else\nJAGE_TEST(other, rest) {}\n#endif\n"
            "#ifndef JAGE_FEATURE\nJAGE_TEST(nofeature, off) {}\n#endif\n", encoding="utf-8")
        (src / "b.cpp").write_text("JAGE_TEST(wrapped, one) {}\nJAGE_TEST(wrapped2, one) {}\n", encoding="utf-8")
        esc = src.as_posix().replace(":", "$:").replace(" ", "$ ")
        ninja = (f"build t/CMakeFiles/jage_a_tests.dir/a.cpp.o: CXX_COMPILER__jage_a_tests_Debug {esc}/a.cpp || order\n"
                 "  DEFINES = -DJAGE_FEATURE=1 /DOTHER\n  FLAGS = -O2\n"
                 f"build t/CMakeFiles/jage_b_tests.dir/b.cpp.obj: CXX_COMPILER__jage_b_tests_Debug {esc}/b.cpp\n"
                 "build t/jage_a_tests: CXX_EXECUTABLE_LINKER__jage_a_tests t/CMakeFiles/jage_a_tests.dir/a.cpp.o\n")
        entries = [("a.alpha", ["/b/t/jage_a_tests", "alpha"]), ("a.gamma", ["/b/t/jage_a_tests", "gamma.one"]),
                   ("a.parent", ["/b/t/jage_a_tests", "parent", "feature"]),
                   ("b.wrapped", ["python3", "run.py", "--", "C:/b/t/jage_b_tests.exe", "wrapped"]),
                   ("a.layout", ["bash", "layout.sh", "/b/t/jage_a_tests"])]

        def expect(name, findings, wanted):
            got = [f.split(": ", 1)[1] for f in findings]
            if got != wanted:
                failures.append(f"self-test {name}: expected {wanted}, got {got}")

        expect("macos", check(tmp, tmp, ninja, entries, "Darwin"), [
            "suite beta of jage_a_tests runs in no ctest entry (add_test ... COMMAND jage_a_tests beta)",
            "test gamma.two of jage_a_tests runs in no ctest entry",
            "suite verb of jage_a_tests runs in no ctest entry (add_test ... COMMAND jage_a_tests verb)",
            "suite wrapped2 of jage_b_tests runs in no ctest entry (add_test ... COMMAND jage_b_tests wrapped2)"])
        expect("windows", check(tmp, tmp, ninja, entries + [("b.all", ["/c/cmake", "-E", "env", "A=1", "/b/t/jage_b_tests"])], "Windows"), [
            "suite beta of jage_a_tests runs in no ctest entry (add_test ... COMMAND jage_a_tests beta)",
            "test gamma.two of jage_a_tests runs in no ctest entry",
            "suite verb of jage_a_tests runs in no ctest entry (add_test ... COMMAND jage_a_tests verb)",
            "suite win of jage_a_tests runs in no ctest entry (add_test ... COMMAND jage_a_tests win)"])
        sub = pathlib.Path(tmp) / "build" / "t"
        sub.mkdir(parents=True)
        (sub.parent / "CTestTestfile.cmake").write_text('subdirs("t")\n', encoding="utf-8")
        (sub / "CTestTestfile.cmake").write_text('add_test("a.alpha" "/b/t/jage_a_tests" "alpha")\n'
                                                 'add_test([=[a.q]=] "/b/x y/jage_a_tests" "say \\"hi\\"" [==[gamma.one]==])\n'
                                                 'set_tests_properties("a.alpha" PROPERTIES ENVIRONMENT "A=1")\n', encoding="utf-8")
        parsed = ctest_entries(sub.parent)
        if parsed != [("a.alpha", ["/b/t/jage_a_tests", "alpha"]), ("a.q", ["/b/x y/jage_a_tests", 'say "hi"', "gamma.one"])]:
            failures.append(f"self-test: CTestTestfile.cmake read as {parsed}")
        if check(tmp, tmp, "", entries, "Darwin") != ["check_test_suites: build.ninja names no target with a JAGE_TEST source"]:
            failures.append("self-test: an empty build.ninja is no finding")
    for f in failures:
        print(f)
    print("check_test_suites self-test: " + ("FAIL" if failures else "ok"))
    return 1 if failures else 0


def main(argv):
    if len(argv) == 2 and argv[1] == "--self-test":
        return self_test()
    if len(argv) != 3:
        print(__doc__.splitlines()[-1])
        return 2
    root, build = argv[1:]
    ninja_dir = find_ninja(build)
    if ninja_dir is None:
        print(f"check_test_suites: no build.ninja in {build} or above it")
        return 1
    findings = check(root, ninja_dir, (ninja_dir / "build.ninja").read_text(encoding="utf-8", errors="replace"),
                     ctest_entries(build), build_system(ninja_dir))
    for f in findings:
        print(f)
    print(f"check_test_suites: {len(findings)} findings")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
