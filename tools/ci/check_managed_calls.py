#!/usr/bin/env python3
"""No engine source calls a managed function pointer except through scripting::managed_call (manual chapter 22, "Sanitizers").

A managed function pointer type is every `typedef ... (*Jage<Name>)(...)` of engine/scripting/include/jage/scripting/abi.h (the
callbacks game code hands the engine and a unit's entry and exit) and every `using <Name> = ... (*)(...)` alias a source file
below engine/scripting declares itself (the runtime's entries in clr_host.cpp, the diagnostic listener). In every C++ source and
header below engine/ and cli/ outside a tests folder, a name declared with such a type (a variable, a parameter, a
member, a std::atomic of it, or an `auto` initialised by a reinterpret_cast to it) is a managed pointer of that file. A finding is
a call of such a name, `name(`, `.name(` or `->name(`, a call of an atomic's `load()` result, or a call of a reinterpret_cast to
such a type: the call belongs inside managed_call(name, arguments...). ALLOWED names a call by file and name with the reason it
is none. One line per finding, exit 1.
Usage: check_managed_calls.py [repository root]; --self-test proves the findings and the passing forms on a tree of its own."""
import pathlib
import re
import sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_temp import temp_dir  # noqa: E402

ABI = "engine/scripting/include/jage/scripting/abi.h"
BOUNDARY = "engine/scripting/include/jage/scripting/managed_call.hpp"
ROOTS = ("engine", "cli")
ALIAS_ROOT = "engine/scripting"
SUFFIXES = {".cpp", ".hpp", ".h", ".mm", ".inl"}

# (file, name): the reason a call of that name in that file is no call of a managed pointer
ALLOWED: dict[tuple[str, str], str] = {}

TYPEDEF = re.compile(r"typedef\s+[^;()]*\(\s*\*\s*(Jage\w+)\s*\)\s*\(")
ALIAS = re.compile(r"\busing\s+(\w+)\s*=\s*[^;()]*\(\s*\*\s*\)\s*\(")
COMMENT = re.compile(r"//[^\n]*|/\*.*?\*/", re.S)
STRING = re.compile(r'"(?:\\.|[^"\\\n])*"')


def strip(text: str) -> str:
    """the text without comments and string contents, line breaks kept"""
    text = COMMENT.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), text)
    return STRING.sub('""', text)


def abi_types(root: pathlib.Path) -> set[str]:
    return set(TYPEDEF.findall(strip((root / ABI).read_text(encoding="utf-8"))))


def sources(root: pathlib.Path) -> list[pathlib.Path]:
    out = []
    for top in ROOTS:
        base = root / top
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            rel = path.relative_to(root)
            if path.suffix in SUFFIXES and path.is_file() and "tests" not in rel.parts and rel.as_posix() != BOUNDARY:
                out.append(path)
    return out


def file_findings(rel: str, raw: str, abi: set[str]) -> list[str]:
    text = strip(raw)
    types = set(abi)
    if rel.startswith(ALIAS_ROOT + "/"):
        types |= set(ALIAS.findall(text))
    used = [t for t in types if re.search(r"\b%s\b" % re.escape(t), text)]
    if not used:
        return []
    any_type = "(?:%s)" % "|".join(sorted(map(re.escape, used)))
    names: set[str] = set()
    atomics: set[str] = set()
    for m in re.finditer(r"\b(?:const\s+)?%s\s+(?:const\s+)?(\w+)\s*(?=[;,)={\[])" % any_type, text):
        names.add(m.group(1))
    for m in re.finditer(r"\bstd::atomic<\s*%s\s*>\s+(\w+)" % any_type, text):
        atomics.add(m.group(1))
    for m in re.finditer(r"\bauto\s*\*?\s*(?:const\s+)?(\w+)\s*=\s*reinterpret_cast<\s*%s\s*>" % any_type, text):
        names.add(m.group(1))
    every_atomic = set(re.findall(r"\bstd::atomic<[^;{}()]*>\s+(\w+)", text))
    found = []

    def report(at: int, what: str, name: str) -> None:
        if (rel, name) in ALLOWED:
            return
        line = text.count("\n", 0, at) + 1
        found.append("%s:%d: %s is a call of a managed function pointer outside scripting::managed_call" % (rel, line, what))

    for name in sorted(names):
        for m in re.finditer(r"(?<![\w:])((?:\w+\s*(?:\.|->)\s*)*)\b%s\s*\(" % re.escape(name), text):
            before = text[:m.start()].rstrip()
            if re.search(r"(?:%s(?:\s+const)?|\b(?:void|bool|int|auto)|[\w>]\s*[*&]|[\w>]\s*>)$" % any_type, before):
                continue  # a declaration of a function or a constructor call of that name
            owner = re.findall(r"\w+", m.group(1))
            if owner and owner[-1] in every_atomic:
                continue  # std::atomic's own member of that name
            report(m.start(), m.group(0).strip() + "...)", name)
    for name in sorted(atomics):
        for m in re.finditer(r"\b%s\s*\.\s*load\s*\([^()]*\)\s*\(" % re.escape(name), text):
            report(m.start(), name + ".load()(...)", name)
    for m in re.finditer(r"\breinterpret_cast<\s*(%s)\s*>\s*\(" % any_type, text):
        depth, i = 1, m.end()
        while i < len(text) and depth > 0:
            depth += {"(": 1, ")": -1}.get(text[i], 0)
            i += 1
        if re.match(r"\s*\(", text[i:]):
            report(m.start(), "reinterpret_cast<%s>(...)(...)" % m.group(1), m.group(1))
    return found


def findings(root: pathlib.Path) -> tuple[list[str], int]:
    abi = abi_types(root)
    out: list[str] = []
    files = sources(root)
    for path in files:
        out += file_findings(path.relative_to(root).as_posix(), path.read_text(encoding="utf-8", errors="replace"), abi)
    return out, len(abi)


def self_test() -> int:
    with temp_dir("managed-calls") as folder:
        (folder / "engine/scripting/include/jage/scripting").mkdir(parents=True)
        (folder / "engine/scripting/src").mkdir(parents=True)
        (folder / "engine/tween/src").mkdir(parents=True)
        (folder / "engine/tween/tests").mkdir(parents=True)
        (folder / ABI).write_text("typedef void (*JageRangeFn)(void* user, uint64_t begin, uint64_t end);\ntypedef int64_t (*JageControlFn)(uint32_t op, int64_t arg);\n"
                                  "#define JAGE_ABI_TABLE_FIELD(ret, name, params, doc) ret(*name) params;\n", encoding="utf-8")
        (folder / BOUNDARY).write_text("template <typename Fn, typename... A> auto managed_call(Fn fn, A&&... a) { return fn(a...); }\n", encoding="utf-8")
        (folder / "engine/scripting/src/bad.cpp").write_text(
            "using LoadFn = int (*)(int handle);\nstruct S { JageRangeFn range = nullptr; LoadFn load = nullptr; };\nstd::atomic<JageControlFn> g_control{nullptr};\n"
            "void a(S& s, S* p) {\n    s.range(nullptr, 0, 1);\n    if (p->load != nullptr && p->load(3) > 1) return;\n    g_control.load()(1, 2);\n"
            "    const JageControlFn fn = g_control.load();\n    fn(1, 2);\n    reinterpret_cast<LoadFn>(p)(4);\n"
            "    auto* entry = reinterpret_cast<JageRangeFn>(p);\n    entry(nullptr, 0, 1);\n}\n", encoding="utf-8")
        (folder / "engine/scripting/src/good.cpp").write_text(
            "using LoadFn = int (*)(int handle);\nstruct S { JageRangeFn range = nullptr; LoadFn load = nullptr; };\nstd::atomic<JageControlFn> g_control{nullptr};\n"
            "void set(JageControlFn fn) { g_control.store(fn); }\n"
            "void a(S& s) {\n    managed_call(s.range, nullptr, 0, 1);\n    // s.range(nullptr, 0, 1);\n    const JageControlFn fn = g_control.load();\n"
            "    if (fn != nullptr) managed_call(fn, 1, 2);\n    log(\"fn(1, 2)\");\n    jobs([fn] { managed_call(fn, 1, 2); });\n}\n", encoding="utf-8")
        (folder / "engine/tween/src/outside.cpp").write_text("using Local = int (*)(int);\nvoid b(Local f, JageRangeFn range) { f(1); range(nullptr, 0, 1); }\n", encoding="utf-8")
        (folder / "engine/tween/tests/test.cpp").write_text("void c(JageRangeFn range) { range(nullptr, 0, 1); }\n", encoding="utf-8")
        found, types = findings(folder)
        want = ["engine/scripting/src/bad.cpp:5:", "engine/scripting/src/bad.cpp:6:", "engine/scripting/src/bad.cpp:7:", "engine/scripting/src/bad.cpp:9:",
                "engine/scripting/src/bad.cpp:10:", "engine/scripting/src/bad.cpp:12:", "engine/tween/src/outside.cpp:2:"]
        got = sorted(f.split(" ")[0] for f in found)
        if types != 2 or got != sorted(want):
            print("check_managed_calls self-test: expected %s of 2 types, got %s of %d" % (sorted(want), got, types))
            for f in found:
                print("  " + f)
            return 1
    print("check_managed_calls self-test: a member, an atomic's load, a local, a cast and an auto of a cast found, in scripting and outside; "
          "managed_call, a comment, a string, a capture, an alias outside scripting and a tests folder pass")
    return 0


def main() -> int:
    if sys.argv[1:] == ["--self-test"]:
        return self_test()
    root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else ".").resolve()
    found, types = findings(root)
    for f in found:
        print(f)
    if found:
        return 1
    print("check_managed_calls: %d managed function pointer types of the ABI, no call outside scripting::managed_call" % types)
    return 0


if __name__ == "__main__":
    sys.exit(main())
