#!/usr/bin/env python3
"""The editor starts a person's programs through one launcher (manual 14, "Programs a command starts").

Scans every non-test .cpp, .hpp and .mm file under engine/editor/src outside engine/editor/src/launch.cpp: a finding is a mention of
launch_detached, open_in_default_app, open_text_file or reveal_in_file_manager however it is qualified or aliased, a run_process or Process start whose
program is a literal system opener (open, xdg-open, gio, explorer, cmd, rundll32), and a raw start of the system (posix_spawn, the exec
family, fork, system, popen, ShellExecute, CreateProcess, WinExec, NSWorkspace, NSTask, LSOpen), since only start_tool applies the MCP rule. ALLOWED names
a start whose program was checked by that rule before.
Usage: check_tool_starts.py [engine root] | --self-test. Exit 1 and one line per finding otherwise."""
import os
import pathlib
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_temp import temp_dir  # noqa: E402

SCOPE = "engine/editor/src"
LAUNCHER = "engine/editor/src/launch.cpp"
SUFFIXES = (".cpp", ".hpp", ".mm")
# (file, the call as written) -> why it starts a program without the launcher; an entry that names nothing is a finding
ALLOWED = {
    ("engine/editor/src/restart.cpp", "platform::launch_detached(platform::ProgramClass::Engine, s.engine, args)"):
        "the starter of the next editor, a process with no session: editor.restart checked the engine before it wrote the file",
    ("engine/editor/src/session.cpp", "platform::launch_detached(platform::ProgramClass::Engine, program, arguments)"):
        "another installed engine on its own project: settle_engine_pin refuses an MCP call before it asks, and the program is one of the user's engines",
    ("engine/editor/src/terms_window.cpp", "platform::open_text_file(path, by, error)"):
        "a licence text of the first start's question, opened by the person's click before there is a session or a command",
}
# on the text with comments and literals blanked
LAUNCHER_NAME = re.compile(r"\b(launch_detached|open_in_default_app|open_text_file|reveal_in_file_manager)\b")
SYSTEM_NAME = re.compile(r"\b(posix_spawnp?|ShellExecute\w*|CreateProcess\w*|WinExec|NSWorkspace|NSTask|LSOpen\w*)\b")
SYSTEM_CALL = re.compile(r"(?:\bstd\s*::\s*|(?<![\w:])::\s*|(?<![\w.>:]))(system|_wsystem|popen|_popen|_wpopen|fork|vfork|exec[lv]p?e?)\s*\(")
# on the text with comments blanked and literals kept
OPENER = re.compile(r"(?:\brun_process|\bstart)\s*\(\s*(?:std\s*::\s*string(?:_view)?\s*[({]\s*)?\"(?:[^\"\\\n]*[/\\])?(open|xdg-open|gio|explorer|cmd|rundll32)(?:\.exe)?\"", re.I)


def blank(text, literals):
    """The text with comments, and with `literals` string and character literals, blanked; line breaks kept."""
    out, i, n = [], 0, len(text)
    while i < n:
        if text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("\n" * text.count("\n", i, j))
            i = j
        elif text[i] in "\"'":
            q, j = text[i], i + 1
            while j < n and text[j] != q:
                j += 2 if text[j] == "\\" else 1
            out.append(q + "\n" * text.count("\n", i, j) + q if literals else text[i:j + 1])
            i = j + 1
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def check(root):
    lines = []
    for path in sorted((root / SCOPE).rglob("*")):
        if path.suffix not in SUFFIXES or "tests" in path.relative_to(root).parts:
            continue
        rel = path.relative_to(root).as_posix()
        if rel == LAUNCHER:
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        code, kept = blank(text, True), blank(text, False)
        found = []
        for (file, call), _ in ALLOWED.items():
            if file != rel:
                continue
            if call not in code:
                found.append((1, f"ALLOWED names a start that is not there: {call}"))
            code = code.replace(call, "")
        for m in LAUNCHER_NAME.finditer(code):
            found.append((code.count("\n", 0, m.start()) + 1, f"starts a program past the launcher: {m.group(1)}"))
        for pattern in (SYSTEM_NAME, SYSTEM_CALL):
            for m in pattern.finditer(code):
                found.append((code.count("\n", 0, m.start()) + 1, f"starts a program through the system past the launcher: {m.group(1)}"))
        for m in OPENER.finditer(kept):
            found.append((kept.count("\n", 0, m.start()) + 1, f"starts the system's opener past the launcher: {m.group(1)}"))
        for line, what in sorted(found):
            lines.append(f"{rel}:{line}: {what} (use start_tool)")
    return lines


def self_test():
    failures = []
    with temp_dir("tool-starts") as tmp:
        root = pathlib.Path(tmp)
        src = root / SCOPE
        (src / "tests").mkdir(parents=True)
        bad = [
            'auto a = platform::launch_detached(program, args);',
            'bool b = platform::open_in_default_app(full);',
            'bool c = platform::reveal_in_file_manager (full, error);',
            'bool c2 = platform::open_text_file(full, by, error);',
            'auto d = p::launch_detached(program, args);',
            'auto e = &jage::platform::open_in_default_app;',
            'using platform::reveal_in_file_manager;',
            'ok = platform::run_process("open", a, r);',
            'ok = p::run_process("/usr/bin/xdg-open", a, r);',
            'ok = proc.start("explorer.exe", a);',
            'ok = run_process(std::string("cmd"), a, r);',
            'int f = posix_spawnp(&pid, file, nullptr, nullptr, argv, envp);',
            'int g = std::system(line.c_str());',
            'int h = ::system(line.c_str());',
            'int i = system(line.c_str());',
            'FILE* k = popen(line.c_str(), "r");',
            'FILE* l = _wpopen(wline, L"r");',
            'pid_t m = fork();',
            'execvp(file, argv);',
            'ShellExecuteW(nullptr, L"open", file, nullptr, nullptr, SW_SHOW);',
            'CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);',
            '[[NSWorkspace sharedWorkspace] openURL:url];',
        ]
        (src / "bad.mm").write_text("\n".join(bad) + "\n", encoding="utf-8")
        (src / "good.cpp").write_text(
            '// platform::launch_detached(program, args) in a comment, std::system(x) too\n'
            'const char* t = "platform::open_in_default_app(x) and popen(y)";\n'
            'auto d = start_tool(s, start, error);\n'
            'world.system(id); w->system(id); ecs::system(id); my_launch_detached(x);\n'
            'const std::vector<std::string> modes{"all", "open", "resolved"};\n'
            'ok = platform::run_process(program, a, r); ok = run_process("git", a, r); op = s.operations().start(desc, error);\n'
            'bool executed = execute(command);\n', encoding="utf-8")
        (src / "launch.cpp").write_text('auto p = platform::launch_detached(start.program, args);\n', encoding="utf-8")
        (src / "tests" / "skipped.cpp").write_text('auto x = platform::launch_detached(p, a);\n', encoding="utf-8")
        out = check(root)
        lines = sorted({int(line.split(":")[1]) for line in out if line.startswith(f"{SCOPE}/bad.mm:")})
        if lines != list(range(1, len(bad) + 1)):
            failures.append(f"bad.mm: expected a finding on each of lines 1 to {len(bad)}, got " + repr(out))
        if any("good.cpp" in line or "launch.cpp" in line or "skipped.cpp" in line for line in out):
            failures.append("a comment, a literal, a member or other name, the launcher or a test file was reported: " + repr(out))
    for f in failures:
        print(f)
    return 1 if failures else 0


def main(argv):
    if len(argv) > 1 and argv[1] == "--self-test":
        return self_test()
    root = pathlib.Path(argv[1] if len(argv) > 1 else pathlib.Path(__file__).resolve().parents[2]).resolve()
    out = check(root)
    for line in out:
        print(line)
    return 1 if out else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
