#!/usr/bin/env python3
"""The optimisation of every C and C++ compile of the engine's build (manual 01, "Build types"; ctest tools.optimization).

Usage: check_optimization.py <engine binary dir> <build type> <msvc|gnu>
       check_optimization.py --self-test <cmake> <engine source dir>

Reads compile_commands.json from the engine's binary directory or the nearest build directory above it (a module's, when the
engine is a subproject) and checks each command whose object lies in the engine's binary directory: it carries every flag the
build type means on that compiler family and none it must not. MSVC and clang-cl compile RelWithDebInfo with /Ob2
(cmake/JageOptimization.cmake); the other compilers keep CMake's flags of the type.
"""
import json
import os
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402

SOURCES = (".c", ".cc", ".cpp", ".cxx", ".m", ".mm")
# nanobind_add_module optimises the Python module for size (-Os, /Os after the type's flags; engine/python/module)
SIZE_TARGETS = ("jage_python.dir",)
# the floating-point fixture's units that compile at -O0 after the type's flags (tools/ci/CMakeLists.txt, tools.fp_strict_pragma)
LEVEL_ZERO_TARGETS = ("jage_fp_strict_pragma_relaxed_o0.dir", "jage_fp_strict_pragma_strict_o0.dir")

# whole debug information, or line tables alone, which the public build and a release compile for their size
DEBUG_INFORMATION = "-g|-gline-tables-only"
# build type -> (flags every command carries, flags none carries); MSVC flags are written with '/' and also match '-'
EXPECTED = {
    "msvc": {
        "RelWithDebInfo": (["/O2", "/Ob2", "/DNDEBUG"], ["/Ob0", "/Ob1"]),
        "Release": (["/O2", "/Ob2", "/DNDEBUG"], ["/Ob0", "/Ob1"]),
        "Debug": (["/Od", "/Ob0"], ["/Ob1", "/Ob2"]),
        "MinSizeRel": (["/O1", "/Ob1", "/DNDEBUG"], ["/Ob0", "/Ob2"]),
    },
    "gnu": {
        "RelWithDebInfo": (["-O2", DEBUG_INFORMATION, "-DNDEBUG"], ["-O0", "-O1", "-O3", "-Os"]),
        "Release": (["-O3", "-DNDEBUG"], ["-O0", "-O1", "-O2", "-Os"]),
        "Debug": (["-g"], ["-DNDEBUG", "-O1", "-O2", "-O3", "-Os"]),
        "MinSizeRel": (["-Os", "-DNDEBUG"], ["-O0", "-O1", "-O2", "-O3"]),
    },
}
# a Debug command under the thread sanitizer compiles at -O1 (cmake/JageSanitizers.cmake)
THREAD_SANITIZED = (["-g", "-O1"], ["-DNDEBUG", "-O2", "-O3", "-Os"])


def tokens(entry):
    if "arguments" in entry:
        return list(entry["arguments"])
    return entry.get("command", "").split()


def has(flag, words, family):
    if family == "msvc":
        return flag in words or "-" + flag[1:] in words
    return any(f in words for f in flag.split("|"))


def find_database(binary_dir):
    here = os.path.abspath(binary_dir)
    while True:
        path = os.path.join(here, "compile_commands.json")
        if os.path.isfile(path):
            return path
        parent = os.path.dirname(here)
        if parent == here:
            return None
        here = parent


def inside(path, root):
    path = os.path.normcase(os.path.abspath(path))
    root = os.path.normcase(os.path.abspath(root))
    return path == root or path.startswith(root.rstrip("\\/") + os.sep)


def check(binary_dir, build_type, family):
    """Returns (errors, number of commands checked)."""
    if family not in EXPECTED:
        return ["the compiler family is msvc or gnu, not '%s'" % family], 0
    if build_type not in EXPECTED[family]:
        return ["build type '%s' has no expectation; the check knows %s" % (build_type, ", ".join(sorted(EXPECTED[family])))], 0
    database = find_database(binary_dir)
    if database is None:
        return ["no compile_commands.json in %s or above it (CMAKE_EXPORT_COMPILE_COMMANDS)" % binary_dir], 0
    with open(database, encoding="utf-8") as f:
        entries = json.load(f)
    errors = []
    checked = 0
    for e in entries:
        if not e.get("file", "").lower().endswith(SOURCES):
            continue
        output = e.get("output", "")
        if not output or not inside(os.path.join(e.get("directory", ""), output), binary_dir):
            continue
        checked += 1
        words = tokens(e)
        thread = family == "gnu" and build_type == "Debug" and "-fsanitize=thread" in words
        need, refuse = THREAD_SANITIZED if thread else EXPECTED[family][build_type]
        parts = os.path.normcase(os.path.normpath(output)).split(os.sep)
        allowed = ["-Os"] if any(os.path.normcase(t) in parts for t in SIZE_TARGETS) else []
        if any(os.path.normcase(t) in parts for t in LEVEL_ZERO_TARGETS):
            allowed.append("-O0")
        missing = [f for f in need if not has(f, words, family)]
        found = [f for f in refuse if f not in allowed and has(f, words, family)]
        if missing or found:
            what = []
            if missing:
                what.append("lacks " + " ".join(missing))
            if found:
                what.append("carries " + " ".join(found))
            errors.append("%s: %s (%s, %s)" % (e["file"], " and ".join(what), build_type, family))
    if checked == 0:
        errors.append("%s has no C or C++ compile command of an object in %s" % (database, binary_dir))
    return errors, checked


def main(argv):
    if len(argv) == 4 and argv[1] == "--self-test":
        return self_test(argv[2], argv[3])
    if len(argv) != 4:
        print(__doc__.strip().splitlines()[2])
        return 2
    binary_dir, build_type, family = argv[1:]
    errors, checked = check(binary_dir, build_type, family)
    for e in errors[:20]:
        print("optimization: " + e)
    if len(errors) > 20:
        print("optimization: %d more commands fail" % (len(errors) - 20))
    if errors:
        return 1
    print("optimization: %d compile commands carry the %s flags of %s" % (checked, family, build_type))
    return 0


def module_flags(cmake, source_dir, work, msvc, flags):
    script = os.path.join(work, "module.cmake")
    with open(script, "w", encoding="utf-8") as f:
        if msvc:
            f.write("set(MSVC 1)\n")
        f.write('set(CMAKE_C_FLAGS_RELWITHDEBINFO "%s")\n' % flags)
        f.write('set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "%s")\n' % flags)
        f.write("include([==[%s]==])\n" % os.path.join(source_dir, "cmake", "JageOptimization.cmake").replace("\\", "/"))
        f.write('message("${CMAKE_C_FLAGS_RELWITHDEBINFO}|${CMAKE_CXX_FLAGS_RELWITHDEBINFO}")\n')
    r = subprocess.run([cmake, "-P", script], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
    return r.stdout.strip()


def self_test(cmake, source_dir):
    failures = []
    with temp_dir("optimization") as work_path:
        work = str(work_path)
        cases = [
            (True, "/O2 /Ob1 /DNDEBUG", "/O2 /Ob2 /DNDEBUG|/O2 /Ob2 /DNDEBUG"),
            (True, "-Ob1 -O2 -DNDEBUG", "/Ob2 -O2 -DNDEBUG|/Ob2 -O2 -DNDEBUG"),
            (False, "/O2 /Ob1 /DNDEBUG", "/O2 /Ob1 /DNDEBUG|/O2 /Ob1 /DNDEBUG"),
            (False, "-O2 -g -DNDEBUG", "-O2 -g -DNDEBUG|-O2 -g -DNDEBUG"),
        ]
        for msvc, flags, want in cases:
            got = module_flags(cmake, source_dir, work, msvc, flags)
            if got != want:
                failures.append("JageOptimization.cmake with MSVC %s turns '%s' into '%s', not '%s'" % ("on" if msvc else "off", flags, got, want))

        build = os.path.join(work, "build")
        engine = os.path.join(build, "jage")
        os.makedirs(engine)

        def write(entries):
            with open(os.path.join(build, "compile_commands.json"), "w", encoding="utf-8") as f:
                json.dump(entries, f)

        def entry(command, output=os.path.join(engine, "core", "a.cpp.obj"), file="a.cpp", arguments=None):
            e = {"directory": build, "file": file, "output": output}
            if arguments is not None:
                e["arguments"] = arguments
            else:
                e["command"] = command
            return e

        msvc_today = r"C:\llvm\bin\clang-cl.exe /nologo -TP /O2 /Ob1 /DNDEBUG -std:c++latest -MD -Zi /Fo core\a.cpp.obj /c a.cpp"
        msvc_inlined = msvc_today.replace("/Ob1", "/Ob2")
        parent = os.path.join(build, "module", "m.cpp.obj")
        expect = [
            ("an /Ob1 command in RelWithDebInfo", [entry(msvc_today)], "RelWithDebInfo", "msvc", False),
            ("a -Ob1 command in RelWithDebInfo", [entry(msvc_inlined.replace("/Ob2", "-Ob1"))], "RelWithDebInfo", "msvc", False),
            ("an /Ob2 command in RelWithDebInfo", [entry(msvc_inlined)], "RelWithDebInfo", "msvc", True),
            ("an /Ob2 command as arguments", [entry(None, arguments=msvc_inlined.split())], "RelWithDebInfo", "msvc", True),
            ("a parent project's /Ob1 command beside the engine's /Ob2", [entry(msvc_inlined), entry(msvc_today, output=parent, file="m.cpp")], "RelWithDebInfo", "msvc", True),
            ("a command without /DNDEBUG", [entry(msvc_inlined.replace(" /DNDEBUG", ""))], "RelWithDebInfo", "msvc", False),
            ("a Release command with /Ob2", [entry(msvc_inlined)], "Release", "msvc", True),
            ("Clang's RelWithDebInfo", [entry("/usr/bin/clang++ -O2 -g -DNDEBUG -o core/a.cpp.o -c a.cpp")], "RelWithDebInfo", "gnu", True),
            ("Clang's RelWithDebInfo with line tables alone", [entry("/usr/bin/clang++ -O2 -DNDEBUG -gline-tables-only -c a.cpp")], "RelWithDebInfo", "gnu", True),
            ("Clang's RelWithDebInfo without debug information", [entry("/usr/bin/clang++ -O2 -DNDEBUG -c a.cpp")], "RelWithDebInfo", "gnu", False),
            ("Clang's RelWithDebInfo with -O3 after -O2", [entry("/usr/bin/clang++ -O2 -g -DNDEBUG -O3 -c a.cpp")], "RelWithDebInfo", "gnu", False),
            ("the Python module's -Os", [entry("/usr/bin/clang++ -O2 -g -DNDEBUG -Os -c a.cpp", output=os.path.join(engine, "python", "CMakeFiles", "jage_python.dir", "a.cpp.o"))], "RelWithDebInfo", "gnu", True),
            ("-Os outside the Python module", [entry("/usr/bin/clang++ -O2 -g -DNDEBUG -Os -c a.cpp")], "RelWithDebInfo", "gnu", False),
            ("the fixture's -O0 unit", [entry("/usr/bin/clang++ -O2 -g -DNDEBUG -O0 -c unit.cpp", output=os.path.join(engine, "tools", "ci", "CMakeFiles", "jage_fp_strict_pragma_strict_o0.dir", "unit.cpp.o"))], "RelWithDebInfo", "gnu", True),
            ("-O0 outside the fixture's units", [entry("/usr/bin/clang++ -O2 -g -DNDEBUG -O0 -c a.cpp")], "RelWithDebInfo", "gnu", False),
            ("Clang's Release", [entry("/usr/bin/clang++ -O3 -DNDEBUG -c a.cpp")], "Release", "gnu", True),
            ("a Debug command with -DNDEBUG", [entry("/usr/bin/clang++ -g -DNDEBUG -c a.cpp")], "Debug", "gnu", False),
            ("a Debug command at -O1", [entry("/usr/bin/clang++ -g -O1 -c a.cpp")], "Debug", "gnu", False),
            ("a thread sanitizer command at -O1", [entry("/usr/bin/clang++ -g -fsanitize=thread -O1 -gline-tables-only -c a.cpp")], "Debug", "gnu", True),
            ("a thread sanitizer command at Debug's -O0", [entry("/usr/bin/clang++ -g -fsanitize=thread -c a.cpp")], "Debug", "gnu", False),
            ("no command of the engine", [entry(msvc_today, output=parent, file="m.cpp")], "RelWithDebInfo", "msvc", False),
            ("a header entry only", [entry(msvc_today, file="a.h")], "RelWithDebInfo", "msvc", False),
            ("an unknown build type", [entry(msvc_inlined)], "Profile", "msvc", False),
        ]
        for name, entries, build_type, family, ok in expect:
            write(entries)
            errors, _ = check(engine, build_type, family)
            if (not errors) != ok:
                failures.append("%s: the check %s (%s)" % (name, "failed" if errors else "passed", "; ".join(errors) or "no error"))
        write([entry(msvc_today)])
        errors, _ = check(engine, "RelWithDebInfo", "msvc")
        print("optimization self-test, the Windows command of today: " + (errors[0] if errors else "no error"))
    for f in failures:
        print("optimization self-test: " + f)
    if failures:
        return 1
    print("optimization self-test: %d module cases and %d command cases pass" % (len(cases), len(expect)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
