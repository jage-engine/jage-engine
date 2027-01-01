#!/usr/bin/env python3
"""Every Linux toolchain install gets CMake 4 from tools/ci/cmake.sh, never the distribution's 3.28 (manual 01, "Engine reference"),
and the CMake files of engine/, cli/ and tests/ name JAGE_ROOT and JAGE_BINARY_ROOT, never CMAKE_SOURCE_DIR or CMAKE_BINARY_DIR, which are
the module's when the engine is a subproject (manual 01, "Modules"); the fixtures, projects of their own, are exempt; and no target names a
library both plainly in target_link_libraries and whole (jage_link_whole_archives, jage_player_link or $<LINK_LIBRARY:WHOLE_ARCHIVE,...>), which puts the
archive on GNU ld's line twice (manual 01, "Whole archives"); and every Python that ctest runs writes UTF-8 (manual 01, "Python tests"):
a Python ctest is registered with jage_python_test, never add_test, every other interpreter call in a CMake file passes
${JAGE_PYTHON_FLAGS} (-X utf8 -u, so a script killed at its limit has its output on the pipe), and every Python that starts Python, and every shell or PowerShell script of the tree, passes -X utf8; and a build step that runs an executable built in this tree goes through
${JAGE_TOOL_LAUNCHER}, which puts the ASan runtime DLLs on PATH under windows-clangcl-asan (manual 01, "Test presets"); and the CLI tests that run the
whole test scene name the water data and the renderer's references by JAGE_ROOT, since a module build's executable finds no checkout above it (manual 01, "Modules"). The self-test also runs a script that prints Han text under
a parent with a narrow locale: with the flags of cmake/JagePythonTest.cmake it passes, with -I too; without them it fails where the
parent can narrow stdout, and where it cannot (a UTF-8 code page) that half says so and is skipped.
Usage: check_cmake.py [repository root] | --self-test. Exit 1 and one line per finding otherwise."""
import io
import os
import pathlib
import re
import subprocess
import sys
import tokenize
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402

CALL = re.compile(r"\b(target_link_libraries|jage_link_whole_archives|jage_player_link|set_property|set)\(([^()]*(?:\([^()]*\)[^()]*)*)\)", re.S)
WHOLE_FEATURE = re.compile(r"\$<LINK_LIBRARY:WHOLE_ARCHIVE,([^>]+)>")
KEYWORDS = {"PRIVATE", "PUBLIC", "INTERFACE"}
# jage_player_link(<target>) links this global list whole (engine/player/CMakeLists.txt)
PLAYER_LIST = "JAGE_PLAYER_WHOLE_ARCHIVES"


def library(name):
    return name.strip('"').replace("::", "_")


def whole_and_plain(texts):
    """(file, target, library) for every library a target links both plainly and whole; `texts` maps a file to its CMake text."""
    variables = {}
    calls = []
    for f, text in texts.items():
        for kind, body in CALL.findall(re.sub(r"#[^\n]*", "", text)):
            words = body.split()
            if not words:
                continue
            if kind == "set":
                variables.setdefault(words[0], set()).update(words[1:])
            elif kind == "set_property":
                named = [w for w in words if w not in ("APPEND", "APPEND_STRING")]
                if named[:3] == ["GLOBAL", "PROPERTY", PLAYER_LIST]:
                    variables.setdefault(PLAYER_LIST, set()).update(named[3:])
            elif kind == "jage_player_link":
                calls.append((f, "jage_link_whole_archives", words[0], ["${" + PLAYER_LIST + "}"]))
            else:
                calls.append((f, kind, words[0], words[1:]))

    def expand(word, seen=frozenset()):
        m = re.fullmatch(r"\$\{(\w+)\}", word)
        if not m:
            return [word]
        if m.group(1) in seen:
            return []
        return [w for v in variables.get(m.group(1), ()) for w in expand(v, seen | {m.group(1)})]

    plain, whole, where = {}, {}, {}
    for f, kind, target, words in calls:
        where.setdefault(target, f)
        for word in (w for raw in words for w in expand(raw)):
            feature = WHOLE_FEATURE.fullmatch(word.strip('"'))
            if kind == "jage_link_whole_archives" or feature:
                whole.setdefault(target, set()).add(library(feature.group(1) if feature else word))
            elif word not in KEYWORDS and not word.startswith(("-", "$<", "${")):
                plain.setdefault(target, set()).add(library(word))
    return sorted((where[t], t, lib) for t in whole for lib in whole[t] & plain.get(t, set()))


PYTHON_REF = r'"?(?:\$\{(?:Python3?_EXECUTABLE|PYTHON[A-Z_]*)\}|Python3?::Interpreter|python3?(?:\.exe)?)"?'
PYTHON_TEST = re.compile(r"\badd_test\(\s*NAME\s+(\S+)\s+COMMAND\s+(?:" + PYTHON_REF + r"|\S+\.py)(?=[\s)])")
PYTHON_CALL = re.compile(r"(?:\bCOMMAND\s+|\brun\(\s*)" + PYTHON_REF + r"(?=[\s)])(?!\s+\$\{JAGE_PYTHON_FLAGS\})")
PYTHON_FLAGS = re.compile(r"^set\(JAGE_PYTHON_FLAGS((?:\s+[^\s)]+)*)\)", re.M)
HAN = "\u9f2f\u9f37\u9f39"


def python_without_flags(texts):
    """(file, line, what) for a Python ctest registered with add_test and an interpreter call without ${JAGE_PYTHON_FLAGS}."""
    found = []
    for f, text in texts.items():
        code = re.sub(r"#[^\n]*", "", text)
        tests = list(PYTHON_TEST.finditer(code))
        for m in tests:
            found.append((f, code.count("\n", 0, m.start()) + 1, f"{m.group(1)} runs Python through add_test, register it with jage_python_test"))
        for m in PYTHON_CALL.finditer(code):
            if not any(test.start() <= m.start() < test.end() for test in tests):
                found.append((f, code.count("\n", 0, m.start()) + 1, "runs Python without ${JAGE_PYTHON_FLAGS}"))
    return found


def spawns_without_utf8(f, text):
    """(file, line, what) for a list that starts with sys.executable and does not go on with "-X", "utf8"; strings are not code."""
    try:
        tokens = [tok for tok in tokenize.generate_tokens(io.StringIO(text).readline) if tok.type not in (tokenize.NL, tokenize.NEWLINE, tokenize.COMMENT)]
    except (tokenize.TokenError, SyntaxError):
        return []
    found = []
    for i in range(len(tokens) - 4):
        if [tok.string for tok in tokens[i:i + 5]] == ["[", "sys", ".", "executable", ","]:
            if [tok.string.strip("\"'") for tok in tokens[i + 5:i + 8]] != ["-X", ",", "utf8"]:
                found.append((f, tokens[i].start[0], "starts Python without -X utf8"))
    return found


RESTART = re.compile(r"\bos\.execv[pe]*\((.*)$")


def restarts_without_unbuffered(f, text):
    """(file, line, what) for an os.execv* restart of Python with -X utf8 but without -u: it prints into ctest's pipe again."""
    found = []
    for n, line in enumerate(text.splitlines(), 1):
        m = RESTART.search(line.split("#", 1)[0])
        if m and re.search(r"[\"']utf8[\"']", m.group(1)) and not re.search(r"[\"']-u[\"']", m.group(1)):
            found.append((f, n, "restarts Python without -u"))
    return found


SCRIPT_INTERPRETER = r'"?(?:\$\{?(?:PY|VPY|PYTHON\w*)\}?|\$(?:py|vpy|python\w*)|(?:[^\s"\'();|&]*[/\\])?python(?:3(?:\.\d+)?)?(?:\.exe)?|py(?:\s+-3(?:\.\d+)?)?)"?'
SHELL_CALL = re.compile(r"(?:^|[;&|(]|\$\(|\b(?:then|do|else|exec|env|nice|time|command)\s)\s*(?:\w+=\S*\s+)*(" + SCRIPT_INTERPRETER + r")(?=\s|$)")
POWERSHELL_CALL = re.compile(r"(?:^|[;{(|]|\bStart-Process\s+(?:-FilePath\s+)?)\s*&?\s*(" + SCRIPT_INTERPRETER + r")(?=\s|$)(?!\s*=)", re.I)
UTF8_NEXT = re.compile(r"\s+(?:-ArgumentList\s+['\"]?|@\(['\"])?-X['\"]?(?:\s*,\s*['\"]?|\s+)utf8\b")


def scripts_without_utf8(f, text):
    """(file, line, what) for a Python started in a shell or PowerShell script without -X utf8 right after the interpreter."""
    call = POWERSHELL_CALL if f.endswith(".ps1") else SHELL_CALL
    found = []
    for n, line in enumerate(text.splitlines(), 1):
        if line.lstrip().startswith("#"):
            continue
        for m in call.finditer(line):
            if not UTF8_NEXT.match(line, m.end(1)):
                found.append((f, n, f"starts Python ({m.group(1).strip()}) without -X utf8"))
    return found


EXECUTABLE = re.compile(r"\badd_executable\(\s*([^\s()$]+)")
STEP_CALL = re.compile(r"\b(add_custom_command|add_custom_target|set)\(([^()]*(?:\([^()]*\)[^()]*)*)\)", re.S)
STEP_WORD = re.compile(r'(?:"(?:[^"\\]|\\.)*"|[^\s"])+')
STEP_KEYWORDS = {"COMMAND", "OUTPUT", "BYPRODUCTS", "DEPENDS", "MAIN_DEPENDENCY", "IMPLICIT_DEPENDS", "DEPFILE", "WORKING_DIRECTORY", "COMMENT", "JOB_POOL",
                 "JOB_SERVER_AWARE", "VERBATIM", "USES_TERMINAL", "COMMAND_EXPAND_LISTS", "APPEND", "TARGET", "ALL", "SOURCES", "PRE_BUILD", "PRE_LINK", "POST_BUILD"}
STEP_COMMENT = re.compile(r'("(?:[^"\\]|\\.)*")|#[^\n]*')  # a # inside a quoted string, as in COMMENT "the C# surface", starts no comment
TARGET_FILE = re.compile(r"\$<TARGET_FILE:([^>]+)>")
TOOL_LAUNCHER = "${JAGE_TOOL_LAUNCHER}"


def program_index(words):
    """Where the program of a COMMAND clause stands: first, or after `${CMAKE_COMMAND} -E env` and its assignments and options."""
    i = 0
    if words[:3] == ["${CMAKE_COMMAND}", "-E", "env"]:
        i = 3
        while i < len(words):
            if words[i] == "--modify":
                i += 2
            elif words[i].startswith("--") or "=" in words[i] or re.fullmatch(r"\$\{\w*ENV\}", words[i]):
                i += 1
            else:
                break
    return i


def unlaunched_tools(texts):
    """(file, line, what) for a build step (add_custom_command, add_custom_target, or a set() that starts with COMMAND) whose program is an
    executable of this tree, a bare target name or $<TARGET_FILE:...>, without ${JAGE_TOOL_LAUNCHER} before it. `texts` maps a file to its CMake text."""
    code = {f: STEP_COMMENT.sub(lambda m: m.group(1) or "", text) for f, text in texts.items()}
    tools = {name for text in code.values() for name in EXECUTABLE.findall(text)}
    found = []
    for f, text in code.items():
        for call in STEP_CALL.finditer(text):
            words = [(w.group(0).strip('"'), call.start(2) + w.start()) for w in STEP_WORD.finditer(call.group(2))]
            if call.group(1) == "set" and (len(words) < 2 or words[1][0] != "COMMAND"):
                continue
            for i, (word, _) in enumerate(words):
                if word != "COMMAND":
                    continue
                clause = []
                for w, at in words[i + 1:]:
                    if w in STEP_KEYWORDS:
                        break
                    clause.append((w, at))
                if not clause:
                    continue
                at_program = program_index([w for w, _ in clause])
                if at_program >= len(clause):
                    continue
                program, at = clause[at_program]
                named = TARGET_FILE.fullmatch(program)
                tool = named.group(1) if named else program if program in tools else None
                if tool:
                    found.append((f, text.count("\n", 0, at) + 1, f"a build step runs {tool} without {TOOL_LAUNCHER} before it; under windows-clangcl-asan the instrumented tool "
                                  "needs the ASan runtime DLLs on PATH and the step dies with 0xc0000139 (manual 01, \"Test presets\")"))
    return found


WATER_DATA = "JAGE_WATER_DATA=${JAGE_ROOT}/engine/water/tests/scenes/data"
RENDERER_REFS = "JAGE_RENDERER_REFERENCE_DIR=${JAGE_ROOT}/engine/renderer/tests/ref"
SCENE_TESTS = {"cli.test_scene_headless": (WATER_DATA, RENDERER_REFS), "cli.server_profile": (WATER_DATA,)}


def scene_env_missing(text):
    """(test, entry) for every entry of SCENE_TESTS that no property call of the test in `text` (cli/CMakeLists.txt) sets."""
    code = re.sub(r"#[^\n]*", "", text)
    calls = re.findall(r"\b(?:set_tests_properties|set_property)\(([^()]*(?:\([^()]*\)[^()]*)*)\)", code, re.S)
    return [(name, entry) for name, entries in SCENE_TESTS.items() for entry in entries
            if not any(re.search(rf"(?<![\w.]){re.escape(name)}(?![\w.])", c) and entry in c for c in calls)]


def python_flags(root):
    m = PYTHON_FLAGS.search((root / "cmake" / "JagePythonTest.cmake").read_text(encoding="utf-8"))
    return m.group(1).split() if m else []


def narrow_run(argv):
    """Runs argv under a parent whose locale is narrow, as Windows' cp1252 is; on POSIX the C locale without coercion."""
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PYTHONIOENCODING", "PYTHONUTF8", "LC_", "LANG"))}
    env.update(PYTHONUTF8="0", PYTHONCOERCECLOCALE="0", LC_ALL="C", LANG="C")
    return subprocess.run(argv, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False)


def encoding_self_test(root, bare_flags=()):
    """(failure, note): the flagged line must print the Han text under the narrow parent, with -I too; the bare line shows the
    failure where the parent can narrow stdout and is skipped where it cannot. bare_flags exists for the skip branch's own check."""
    flags = python_flags(root)
    if flags != ["-X", "utf8", "-u"]:
        return f"cmake/JagePythonTest.cmake sets JAGE_PYTHON_FLAGS to {flags}, not -X utf8 -u", ""
    with temp_dir("check-cmake") as tmp:
        script = pathlib.Path(tmp) / "han.py"
        script.write_text(f"print({HAN!r})\n", encoding="utf-8")
        interpreter = [sys.executable]  # the bare line is the red case
        for extra in ([], ["-I"]):
            done = narrow_run([*interpreter, *flags, *extra, str(script)])
            if done.returncode != 0 or done.stdout.decode("utf-8", "replace").strip() != HAN:
                return f"{' '.join(flags + extra)} under the narrow parent exited {done.returncode}: {done.stderr.decode('utf-8', 'replace').strip()[-200:]}", ""
        bare = narrow_run([*interpreter, *bare_flags, str(script)])
    if bare.returncode != 0 and b"UnicodeEncodeError" in bare.stderr:
        return "", "the bare interpreter fails with UnicodeEncodeError under the narrow parent: the red half is shown"
    if bare.returncode == 0 and bare.stdout.decode("utf-8", "replace").strip() == HAN:
        return "", "the bare interpreter is UTF-8 here, the narrow parent cannot show the failure: skipped"
    return f"the bare line exited {bare.returncode} for another reason: {bare.stderr.decode('utf-8', 'replace').strip()[-200:]}", ""


def install_findings(root):
    """Where a workflow, or a script beside one, installs Linux build tools: CMake comes from tools/ci/cmake.sh, never from the distribution."""
    files = sorted((root / ".github" / "workflows").glob("*.yml")) + sorted((root / ".github").glob("*.sh")) + [root / "tools" / "ci" / "linux-tsan.sh"]
    findings = []
    for f in files:
        text = f.read_text(encoding="utf-8")
        installs = [line.strip() for line in text.splitlines() if "apt-get install" in line or re.match(r"\s*packages\+?=\(", line)]
        for line in installs:
            if re.search(r"(^|[\s(])cmake([\s)]|$)", line):
                findings.append(f"{f.name}: installs the distribution's cmake: {line}")
        # every Ninja install has its cmake.sh, script-mode calls have no Ninja
        toolchains = sum(1 for line in installs if re.search(r"[\s(]ninja-build([\s)]|$)", line))
        setups = sum(1 for line in text.splitlines() if "tools/ci/cmake.sh" in line)
        if setups < toolchains:
            findings.append(f"{f.name}: {toolchains} Linux build tool installs (ninja-build) but {setups} calls of tools/ci/cmake.sh")
    return findings


def self_test():
    root = pathlib.Path(__file__).resolve().parents[2]
    with temp_dir("check-cmake") as tmp:
        tree = pathlib.Path(tmp)
        for name, text in ((".github/workflows/a.yml", "      - run: sudo apt-get install -y cmake\n"), (".github/b.sh", "packages=(clang ninja-build)\n"),
                           (".github/c.sh", "apt-get install -y ninja-build\nbin=$(tools/ci/cmake.sh)\n"), ("tools/ci/linux-tsan.sh", "true\n")):
            (tree / name).parent.mkdir(parents=True, exist_ok=True)
            (tree / name).write_text(text, encoding="utf-8")
        got = install_findings(tree)
    want = ["a.yml: installs the distribution's cmake: - run: sudo apt-get install -y cmake", "b.sh: 1 Linux build tool installs (ninja-build) but 0 calls of tools/ci/cmake.sh"]
    if got != want:
        print(f"self-test failed: the installs of the workflows and their scripts are {got}, not {want}")
        return 1
    with temp_dir("check-cmake") as tmp:
        f = pathlib.Path(tmp) / "CMakeLists.txt"
        f.write_text('''add_test(NAME a COMMAND Python3::Interpreter x.py)
add_test(NAME b COMMAND ${Python3_EXECUTABLE} -I x.py
    more)
add_test(NAME c COMMAND "${Python_EXECUTABLE}" -m mypy)
add_test(NAME d COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/x.py)
execute_process(COMMAND "${Python_EXECUTABLE}" -c "import numpy")
run(${PYTHON} -I y.py)
jage_python_test(NAME e COMMAND -I x.py)
jage_python_test(NAME f PYTHON "${Python_EXECUTABLE}" COMMAND x.py "")
execute_process(COMMAND "${Python_EXECUTABLE}" ${JAGE_PYTHON_FLAGS} -c "import numpy")
run(${PYTHON_MODULE} ${JAGE_PYTHON_FLAGS} -I y.py)
add_test(NAME g COMMAND jage_core_tests geo)
# add_test(NAME h COMMAND Python3::Interpreter x.py)
''', encoding="utf-8")
        got = [(n, what.split()[0]) for _, n, what in python_without_flags({f.name: f.read_text(encoding="utf-8")})]
    want = [(1, "a"), (2, "b"), (4, "c"), (5, "d"), (6, "runs"), (7, "runs")]
    if sorted(got) != want:
        print(f"self-test failed: the Python registrations and calls without UTF-8 are {sorted(got)}, not {want}")
        return 1
    spawns = 'subprocess.run([sys.executable, "s.py"])\nsubprocess.run([sys.executable, "-X", "utf8", "s.py"])\nTEXT = "[sys.executable, s]"\n'
    got = [n for _, n, _ in spawns_without_utf8("s.py", spawns)]
    if got != [1]:
        print(f"self-test failed: the Python spawns without -X utf8 are on lines {got}, not [1]")
        return 1
    restarts = 'os.execve(exe, [exe, "-X", "utf8", s] + a, env)\nos.execve(exe, [exe, "-X", "utf8", "-u", s], env)\nos.execv(exe, [exe, s])\n'
    got = [n for _, n, _ in restarts_without_unbuffered("r.py", restarts)]
    if got != [1]:
        print(f"self-test failed: the Python restarts without -u are on lines {got}, not [1]")
        return 1
    shell = ('python3 -I "$HERE/x.py" a\nBIN=$("$DIR/venv/bin/python" -c \'print(1)\')\n"$VPY" -m mypy t\n'
             'if [ -x a ]; then python3 x.py; fi\napt-get install -y python3 python3-venv\n# python3 x.py\n'
             'python3 -X utf8 -I "$HERE/x.py"\nBIN=$("$DIR/venv/bin/python" -X utf8 -c \'print(1)\')\n"$VPY" -X utf8 -m mypy t\n')
    got = [n for _, n, _ in scripts_without_utf8("t.sh", shell)]
    if got != [1, 2, 3, 4]:
        print(f"self-test failed: the shell lines that start Python without -X utf8 are {got}, not [1, 2, 3, 4]")
        return 1
    powershell = ("& $py -c \"import sys\"\n& $vpy (Join-Path $tests 'run.py') unit; $unit = $LASTEXITCODE\npython x.py\n"
                  "Start-Process -FilePath $py -ArgumentList 'x.py'\n$py = (Get-Command python).Source\n"
                  "& $py -X utf8 -I x.py\n& $vpy -X utf8 (Join-Path $tests 'run.py') unit\nStart-Process $py -ArgumentList '-X utf8 x.py'\n")
    got = [n for _, n, _ in scripts_without_utf8("t.ps1", powershell)]
    if got != [1, 2, 3, 4]:
        print(f"self-test failed: the PowerShell lines that start Python without -X utf8 are {got}, not [1, 2, 3, 4]")
        return 1
    steps = ("add_executable(jage-shaderc t.cpp)\nadd_executable(jage s.cpp)\n"
             "add_custom_command(OUTPUT a COMMAND jage-shaderc canvas --out x\n    COMMAND ${CMAKE_COMMAND} -E touch s DEPENDS jage-shaderc)\n"
             "add_custom_command(OUTPUT b COMMAND ${JAGE_TOOL_LAUNCHER} jage-shaderc canvas\n    COMMAND jage-shaderc canvas)\n"
             "add_custom_target(c COMMAND $<TARGET_FILE:jage> docs)\n"
             "add_custom_target(d COMMAND ${JAGE_TOOL_LAUNCHER} $<TARGET_FILE:jage> docs)\n"
             "add_custom_target(e COMMAND ${CMAKE_COMMAND} -E env A=1 \"B=2\" $<TARGET_FILE:jage> splash)\n"
             "add_custom_target(f COMMAND ${CMAKE_COMMAND} -E env A=1 ${JAGE_TOOL_LAUNCHER} $<TARGET_FILE:jage> splash)\n"
             "add_custom_target(g COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:jage> dst)\n"
             "add_custom_target(h COMMAND ${CMAKE_COMMAND} -E env --modify \"PATH=path_list_prepend:x\" \"$<TARGET_FILE:jage>\" python)\n"
             "set(_stage COMMAND ${CMAKE_COMMAND} -E env JAGE_BATCH=1 $<TARGET_FILE:jage> splash)\n"
             "set(_stage_ok COMMAND ${CMAKE_COMMAND} -E env JAGE_BATCH=1 ${JAGE_TOOL_LAUNCHER} $<TARGET_FILE:jage> splash)\n"
             "add_custom_command(OUTPUT i COMMAND ${DOTNET} build x.csproj COMMAND other_tool jage)\n"
             "add_custom_command(TARGET t POST_BUILD COMMAND jage docs)\n"
             "# add_custom_target(j COMMAND jage docs)\nadd_test(NAME k COMMAND $<TARGET_FILE:jage> x)\nset(_n jage COMMAND)\n"
             "add_custom_command(OUTPUT l\n    COMMAND jage csharp\n    COMMENT \"Generating the C# surface\")  # a note\n")
    got = [n for _, n, _ in unlaunched_tools({"CMakeLists.txt": steps})]
    want = [3, 6, 7, 9, 12, 13, 16, 21]
    if got != want:
        print(f"self-test failed: the build steps that run a tool of the tree without ${{JAGE_TOOL_LAUNCHER}} are on lines {got}, not {want}")
        return 1
    scene = ('set_tests_properties(cli.test_scene_headless PROPERTIES ENVIRONMENT "A=1;JAGE_WATER_DATA=${JAGE_ROOT}/engine/water/tests/scenes/data")\n'
             '# set_tests_properties(cli.server_profile PROPERTIES ENVIRONMENT "JAGE_WATER_DATA=${JAGE_ROOT}/engine/water/tests/scenes/data")\n'
             'set_tests_properties(cli.server_profile_x PROPERTIES ENVIRONMENT "JAGE_WATER_DATA=${JAGE_ROOT}/engine/water/tests/scenes/data")\n')
    want = [("cli.test_scene_headless", RENDERER_REFS), ("cli.server_profile", WATER_DATA)]
    if scene_env_missing(scene) != want:
        print(f"self-test failed: the test-scene environment entries missing are {scene_env_missing(scene)}, not {want}")
        return 1
    failed, note = encoding_self_test(root)
    if failed:
        print(f"self-test failed: {failed}")
        return 1
    print(f"check_cmake.py self-test: {note}")
    with temp_dir("check-cmake") as tmp:
        f = pathlib.Path(tmp) / "CMakeLists.txt"
        f.write_text("set(_whole jage_b)\n"
                     "target_link_libraries(t PRIVATE jage::test jage::a\n    jage::platform)\njage_link_whole_archives(t jage_a)\n"
                     "target_link_libraries(u PRIVATE jage::b)  # jage::c\njage_link_whole_archives(u ${_whole})\n"
                     "target_link_libraries(v PRIVATE \"$<LINK_LIBRARY:WHOLE_ARCHIVE,jage::c>\" jage::c)\n"
                     "target_link_libraries(w PRIVATE jage::test)\njage_link_whole_archives(w jage_a)\n"
                     "set_property(GLOBAL PROPERTY JAGE_PLAYER_WHOLE_ARCHIVES jage_player ${_twins})\nset(_twins jage_d_render)\n"
                     "target_link_libraries(x PRIVATE jage::test jage::player)\njage_player_link(x)\n"
                     "jage_player_link(y)\ntarget_link_libraries(y PRIVATE jage::d_render)\n"
                     "target_link_libraries(z PRIVATE jage::test)\njage_player_link(z)\n"
                     "set_property(GLOBAL APPEND PROPERTY JAGE_PLAYER_WHOLE_ARCHIVES jage_e)\njage_player_link(q)\ntarget_link_libraries(q PRIVATE jage::e)\n"
                     "set(_self ${_self} jage_f)\njage_link_whole_archives(r ${_self})\ntarget_link_libraries(r PRIVATE jage::f)\n", encoding="utf-8")
        got = [(t, lib) for _, t, lib in whole_and_plain({f.name: f.read_text(encoding="utf-8")})]
    want = [("q", "jage_e"), ("r", "jage_f"), ("t", "jage_a"), ("u", "jage_b"), ("v", "jage_c"), ("x", "jage_player"), ("y", "jage_d_render")]
    if got != want:
        print(f"self-test failed: the libraries linked both whole and plain are {got}, not {want}")
        return 1
    print("check_cmake.py self-test: a library both whole and plain is found, through a variable (a self-referencing one too), the link feature and jage_player_link with an appended list too; a Python ctest or call "
          "without UTF-8 is found, in shell and PowerShell scripts too; the Han line passes under a narrow parent with -X utf8, with -I too; a build step that runs a tool of the tree without ${JAGE_TOOL_LAUNCHER} is found, through env too; a test-scene test without its water data or renderer references is found")
    return 0


if len(sys.argv) > 1 and sys.argv[1] == "--self-test":
    sys.exit(self_test())
root = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[2]
findings = install_findings(root)
for base in ("engine", "cli", "tests"):
    for f in sorted((root / base).rglob("*")):
        if f.name != "CMakeLists.txt" and f.suffix != ".cmake" or "fixture" in f.relative_to(root).as_posix():
            continue
        for n, line in enumerate(f.read_text(encoding="utf-8").splitlines(), 1):
            if re.search(r"CMAKE_(SOURCE|BINARY)_DIR\b", line):
                findings.append(f"{f.relative_to(root).as_posix()}:{n}: names the outermost project's directory, use JAGE_ROOT or JAGE_BINARY_ROOT")
cmake_texts = {f.relative_to(root).as_posix(): f.read_text(encoding="utf-8") for base in ("engine", "cli", "tests", "tools")
               for f in sorted((root / base).rglob("CMakeLists.txt")) if "fixture" not in f.relative_to(root).as_posix()}
cmake_texts["CMakeLists.txt"] = (root / "CMakeLists.txt").read_text(encoding="utf-8")


def sources(bases, *patterns):
    """The tree's files of these patterns, without installed packages and hidden folders."""
    for base in bases:
        for f in sorted({f for pattern in patterns for f in (root / base).rglob(pattern)}):
            if not any(part == "node_modules" or part.startswith(".") for part in f.relative_to(root).parts):
                yield f


python_texts = {f.relative_to(root).as_posix(): f.read_text(encoding="utf-8") for f in sources(("engine", "cli", "tests", "tools", "cmake"), "CMakeLists.txt", "*.cmake")}
python_texts["CMakeLists.txt"] = cmake_texts["CMakeLists.txt"]
for f, n, what in python_without_flags(python_texts):
    findings.append(f"{f}:{n}: {what} (manual 01, \"Python tests\")")
launcher_texts = {f.relative_to(root).as_posix(): f.read_text(encoding="utf-8") for f in sources(("engine", "cli", "tests", "tools", "cmake", "templates"), "CMakeLists.txt", "*.cmake")
                  if "fixture" not in f.relative_to(root).as_posix()}
launcher_texts["CMakeLists.txt"] = cmake_texts["CMakeLists.txt"]
for f, n, what in unlaunched_tools(launcher_texts):
    findings.append(f"{f}:{n}: {what}")
for f in sources(("engine", "cli", "tests", "tools"), "*.py"):
    for name, n, what in spawns_without_utf8(f.relative_to(root).as_posix(), f.read_text(encoding="utf-8")):
        findings.append(f"{name}:{n}: {what} (manual 01, \"Python tests\")")
    for name, n, what in restarts_without_unbuffered(f.relative_to(root).as_posix(), f.read_text(encoding="utf-8")):
        findings.append(f"{name}:{n}: {what} (manual 01, \"Python tests\")")
for f in sources(("tools", "engine", "cli", "tests"), "*.sh", "*.ps1"):
    for name, n, what in scripts_without_utf8(f.relative_to(root).as_posix(), f.read_text(encoding="utf-8")):
        findings.append(f"{name}:{n}: {what} (manual 01, \"Python tests\")")
for f, target, lib in whole_and_plain(cmake_texts):
    findings.append(f"{f}: {target} links {lib} both whole and plainly, so GNU ld reads the archive twice; name it in the whole link only")
for name, entry in scene_env_missing((root / "cli" / "CMakeLists.txt").read_text(encoding="utf-8")):
    findings.append(f"cli/CMakeLists.txt: {name} does not set {entry}, so in a module build its jage finds no checkout above it (manual 01, \"Modules\")")
for line in findings:
    print(line)
sys.exit(1 if findings else 0)
