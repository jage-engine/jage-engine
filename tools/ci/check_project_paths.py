#!/usr/bin/env python3
"""Editor command files reach project files only through the checked path functions (manual 14, "Paths a command takes").

Scans every non-test .cpp, .hpp and .mm file under engine/editor/src:
- G1, root joins: a platform::join( whose first argument holds a project root (project_folder(), assets_dir(, assets_folder(, a
  project's folder(), any root(), resolved(), as_given()) and whose second argument is no string literal; a root followed by + and a
  literal that starts with "/" or is '/', then + and a value; and a std::filesystem path joined with the / operator. Such a value goes
  through project_path, assets_path, write_project_path, project_file, write_project_output or assets::project_file instead.
- G5, second resolvers: platform::path_inside( is called only by ResolvedRoot, never from a command file.
An entry of ALLOWED names one such expression in one file with its reason; an entry that names nothing is a finding.
Blind spots, trusted to review: a root held in a local under another name, a join through another helper, listings and removals.
Usage: check_project_paths.py [engine root] | --self-test. Exit 1 and one line per finding otherwise."""
import os
import pathlib
import re
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_temp import temp_dir  # noqa: E402

ROOT_TOKENS = ("project_folder()", "assets_dir(", "assets_folder(", "project_->folder()", "project()->folder()", "project->folder()", "project().folder()",
               "->root()", ".root()", ".resolved()", "->resolved()", "as_given()")
SCOPE = "engine/editor/src"
SUFFIXES = (".cpp", ".hpp", ".mm")

# (file below the engine root, the expression as written with spaces folded) -> reason
ALLOWED = {
    ("engine/editor/src/shader_globals_commands.cpp", "platform::join(s.project()->folder(), renderer::kShaderGlobalsFile)"):
        "the constant name of the project's own file, no value of a caller",
    ("engine/editor/src/build_panel.cpp", 'platform::join(platform::join(s.project_folder(), "builds"), platform_of(a))'):
        "the default build folder: platform_named refuses a platform that is no name before any use",
    ("engine/editor/src/device_commands.cpp", 'platform::join(platform::join(s.project_folder(), "builds"), platform)'):
        "the default build folder: platform_name refuses a platform that is no name before any use",
    ("engine/editor/src/shader_globals_commands.cpp", "platform::join(s.project()->folder(), renderer::kShaderGlobalsFile)"):
        "one file of the engine's own fixed name, no value of a caller",
    ("engine/editor/src/launch.cpp", "platform::join(s.project_folder(), folded)"):
        "a file a program opens, project_path checked it first: the spelling the project was opened with, as its project folder argument",
}


def strip_comments(text):
    out, i, n = [], 0, len(text)
    while i < n:
        if text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
        elif text[i] in "\"'":
            q, j = text[i], i + 1
            while j < n and text[j] != q:
                j += 2 if text[j] == "\\" else 1
            out.append(text[i:j + 1])
            i = j + 1
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def arguments(text, open_at):
    """The top-level arguments of the call whose '(' is at open_at, and the index after its ')'."""
    depth, start, args, i, n = 0, open_at + 1, [], open_at, len(text)
    while i < n:
        c = text[i]
        if c in "\"'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            i = j + 1
            continue
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
            if depth == 0:
                args.append(text[start:i].strip())
                return args, i + 1
        elif c == "," and depth == 1:
            args.append(text[start:i].strip())
            start = i + 1
        i += 1
    return args, n


def literal(arg):
    return re.fullmatch(r'"(?:[^"\\]|\\.)*"', arg) is not None


def holds_root(arg):
    return any(t in arg for t in ROOT_TOKENS)


def fold(text):
    return re.sub(r"\s+", " ", text).replace("( ", "(").replace(" )", ")")


def findings_in(rel, text):
    code = strip_comments(text)
    found = []
    for m in re.finditer(r"platform::join\(", code):
        args, end = arguments(code, m.end() - 1)
        if len(args) == 2 and holds_root(args[0]) and not literal(args[1]):
            found.append(("G1", code.count("\n", 0, m.start()) + 1, fold(code[m.start():end])))
    roots = r"(project_folder\(\)|assets_dir\([^)]*\)|assets_folder\([^)]*\)|folder\(\)|root\(\)|resolved\(\)|as_given\(\))"
    for m in re.finditer(roots + r"\s*\+\s*(\"/(?:[^\"\\]|\\.)*\"|'/')\s*\+\s*([A-Za-z_][^;,)]*)", code):
        found.append(("G1", code.count("\n", 0, m.start()) + 1, fold(m.group(0))))
    for m in re.finditer(r"(std::filesystem::path|fs::path)\b[^;]*?\)\s*/\s*[A-Za-z_\"]", code):
        found.append(("G1", code.count("\n", 0, m.start()) + 1, fold(m.group(0))))
    for m in re.finditer(r"\bplatform::path_inside\(", code):
        found.append(("G5", code.count("\n", 0, m.start()) + 1, "platform::path_inside("))
    return found


def check(root, allowed):
    lines, used = [], set()
    base = root / SCOPE
    for path in sorted(base.rglob("*")):
        if path.suffix not in SUFFIXES or "tests" in path.relative_to(root).parts:
            continue
        rel = path.relative_to(root).as_posix()
        for rule, line, expr in findings_in(rel, path.read_text(encoding="utf-8", errors="replace")):
            if (rel, expr) in allowed:
                used.add((rel, expr))
                continue
            what = "joins a value to a project root unchecked" if rule == "G1" else "resolves a path itself; ResolvedRoot is the one resolver"
            lines.append(f"{rel}:{line}: {rule} {what}: {expr}")
    for key in sorted(set(allowed) - used):
        lines.append(f"{key[0]}: ALLOWED names nothing: {key[1]}")
    return lines


def self_test():
    failures = []
    with temp_dir("project-paths") as tmp:
        root = pathlib.Path(tmp)
        src = root / SCOPE
        src.mkdir(parents=True)
        (src / "bad.cpp").write_text(
            'std::string a = platform::join(s.project_folder(), path);\n'
            'std::string b = platform::join(platform::join(s.project_folder(), "assets"), clip);\n'
            'std::string c = platform::join(assets_dir(s), a.str("path"));\n'
            'std::string d = s.project_folder() + "/" + name;\n'
            'bool e = platform::path_inside(root, rel, full, error);\n'
            'std::string f = s.project_folder() + "/assets/" + clip;\n'
            'std::string g = db.root() + \'/\' + rel;\n'
            'auto h = std::filesystem::path(s.project_folder()) / name;\n'
            'std::string i = platform::join(x.root(), rel);\n', encoding="utf-8")
        (src / "good.cpp").write_text(
            'std::string a = platform::join(s.project_folder(), "cache");\n'
            '// platform::join(s.project_folder(), path) in a comment\n'
            'std::string b = platform::join(folder, name);\n'
            'std::string e = s.project_folder() + "." + suffix;\n'
            'std::string c = platform::join(platform::join(s.project_folder(), "builds"), platform_of(a));\n'
            'bool d = project_path(s, "path", path, full, error);\n', encoding="utf-8")
        (src / "tests").mkdir()
        (src / "tests" / "skipped.cpp").write_text('auto x = platform::join(s.project_folder(), path);\n', encoding="utf-8")
        allowed = {("engine/editor/src/good.cpp", 'platform::join(platform::join(s.project_folder(), "builds"), platform_of(a))'): "fixture",
                   ("engine/editor/src/good.cpp", "platform::join(s.project_folder(), gone)"): "stale"}
        out = check(root, allowed)
        bad = [line for line in out if line.startswith("engine/editor/src/bad.cpp")]
        if len(bad) != 9 or sum(" G1 " in line for line in bad) != 8 or sum(" G5 " in line for line in bad) != 1:
            failures.append("bad.cpp: expected eight G1 and one G5 findings, got " + repr(bad))
        if any(line.startswith("engine/editor/src/good.cpp:") and "ALLOWED names nothing" not in line for line in out):
            failures.append("good.cpp: a literal child, a comment, a plain folder or an ALLOWED entry was reported: " + repr(out))
        if not any("ALLOWED names nothing" in line and "gone" in line for line in out):
            failures.append("a stale ALLOWED entry was not reported: " + repr(out))
        if any("skipped.cpp" in line for line in out):
            failures.append("a file below tests/ was scanned")
    for f in failures:
        print(f)
    return 1 if failures else 0


def main(argv):
    if len(argv) > 1 and argv[1] == "--self-test":
        return self_test()
    root = pathlib.Path(argv[1] if len(argv) > 1 else pathlib.Path(__file__).resolve().parents[2]).resolve()
    out = check(root, ALLOWED)
    for line in out:
        print(line)
    return 1 if out else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
