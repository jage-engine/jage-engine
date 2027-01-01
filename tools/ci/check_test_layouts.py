"""Verify test project layouts hold only git-tracked files, sync_project.cmake drops stale files, and no test copies a project raw (manual 01, "Test layouts")."""
from __future__ import annotations
import os
import pathlib
import re
import shutil
import subprocess
import sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_git import isolated_git  # noqa: E402
from test_temp import temp_dir  # noqa: E402

_FIXED_IGNORE_RES = (
    re.compile(r"(^|/)(cache|builds|bin|obj|\.git|\.vs|\.vscode|\.idea|__pycache__)/"),
    re.compile(r"(^|/)cmake-build-[^/]+/"),
    re.compile(r"(^|/)(\.DS_Store|Thumbs\.db|CMakeUserPresets\.json|compile_commands\.json)$"),
    re.compile(r"(^|/)\._[^/]+$"),
    re.compile(r"\.(tmp|log|user|suo|swp|pyc)$"),
    re.compile(r"(^|/)(\.hold-[^/]*\.lock|\.holds\.lock|\.jage-probe-[^/]*|[^/]*\.tmp-[^/]*)$"),
)
# engine runtime output under a layout project's own top-level cache folder, not tracked source
_LAYOUT_RUNTIME_OUTPUT_DIR = "cache/"


def _gitignore_regexes(gitignore_path: pathlib.Path, prefix: str) -> list[re.Pattern[str]]:
    out: list[re.Pattern[str]] = []
    if not gitignore_path.is_file():
        return out
    pfx = re.escape(prefix) if prefix else ""
    for raw in gitignore_path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or line.startswith("!"):
            continue
        dir_only = line.endswith("/")
        if dir_only:
            line = line.rstrip("/")
        anchored = False
        if line.startswith("/"):
            anchored = True
            line = line.lstrip("/")
        elif "/" in line:
            anchored = True
        if not line:
            continue
        # escape regex metacharacters except * and ?, then translate glob wildcards (same rules as cmake/JageSyncProject.cmake)
        parts: list[str] = []
        for ch in line:
            if ch == "*":
                parts.append("[^/]*")
            elif ch == "?":
                parts.append("[^/]")
            else:
                parts.append(re.escape(ch))
        expr = "".join(parts)
        if dir_only:
            pat = f"^{pfx}{expr}/" if anchored else f"^{pfx}(.+/)?{expr}/"
        else:
            pat = f"^{pfx}{expr}(/|$)" if anchored else f"^{pfx}(.+/)?{expr}(/|$)"
        out.append(re.compile(pat))
    return out


def fallback_files(project_dir: pathlib.Path) -> set[str]:
    ignore_res: list[re.Pattern[str]] = []
    for gi in project_dir.rglob(".gitignore"):
        if not gi.is_file():
            continue
        rel_dir = gi.parent.relative_to(project_dir).as_posix()
        prefix = "" if rel_dir == "." else f"{rel_dir}/"
        ignore_res.extend(_gitignore_regexes(gi, prefix))
    wanted: set[str] = set()
    for p in project_dir.rglob("*"):
        if not p.is_file():
            continue
        rel = p.relative_to(project_dir).as_posix()
        if any(rx.search(rel) for rx in _FIXED_IGNORE_RES):
            continue
        if any(rx.search(rel) for rx in ignore_res):
            continue
        wanted.add(rel)
    return wanted


def try_git_tracked_files(project_dir: pathlib.Path) -> set[str] | None:
    try:
        inside = subprocess.run(
            ["git", "-C", str(project_dir), "rev-parse", "--is-inside-work-tree"],
            capture_output=True, text=True,
        )
        if inside.returncode != 0 or inside.stdout.strip() != "true":
            return None
        ign = subprocess.run(
            ["git", "-C", str(project_dir), "check-ignore", "-q", str(project_dir)],
            capture_output=True, text=True,
        )
        if ign.returncode == 0:
            return None
        ls = subprocess.run(
            ["git", "-C", str(project_dir), "-c", "core.quotePath=false", "ls-files"],
            capture_output=True, text=True,
        )
    except OSError:
        return None
    if ls.returncode != 0 or not ls.stdout.strip():
        return None
    return {line.strip() for line in ls.stdout.splitlines() if line.strip() and (project_dir / line.strip()).is_file()}


def wanted_files(project_dir: pathlib.Path) -> tuple[set[str], bool]:
    tracked = try_git_tracked_files(project_dir)
    if tracked is not None:
        return tracked, True
    return fallback_files(project_dir), False


def _ignore_vanished(error: OSError) -> None:
    if not isinstance(error, (FileNotFoundError, NotADirectoryError)):
        raise error


def layout_files(layout_dir: pathlib.Path, after_listing=None) -> set[str]:
    """The files of a layout, relative and in posix form; a folder or file a running test removes while the walk reads is left out."""
    found: set[str] = set()
    for root, _dirs, files in os.walk(layout_dir, onerror=_ignore_vanished):
        for name in files:
            full = os.path.join(root, name)
            if os.path.isfile(full):
                found.add(pathlib.Path(full).relative_to(layout_dir).as_posix())
        if after_listing is not None:
            after_listing(pathlib.Path(root))
    return found


def layout_untracked(source_dir: pathlib.Path, layout_dir: pathlib.Path) -> list[str]:
    if not layout_dir.is_dir():
        return []
    wanted, _ = wanted_files(source_dir)
    return sorted(layout_files(layout_dir) - wanted)


def check_layouts(repo_root: pathlib.Path, build_root: pathlib.Path) -> tuple[list[str], bool]:
    source = repo_root / "tests" / "testgame" / "project"
    wanted, used_git = wanted_files(source)
    findings: list[str] = []
    for rel in ("player/testgame/content", "player/testgame-project"):
        layout = build_root / rel
        if not layout.is_dir():
            continue
        actual = {item for item in layout_files(layout) if not item.startswith(_LAYOUT_RUNTIME_OUTPUT_DIR)}
        for item in sorted(actual - wanted):
            kind = "tracked" if used_git else "in archive fallback"
            findings.append(f"{rel}/{item}: file in test layout is not {kind} under tests/testgame/project")
    return findings, used_git


# A raw folder copy in a test (manual 01, "Test layouts"): every folder copy goes through a project copy helper or is listed below.
_HOLDER_NAME = re.compile(r"^[\w-]*(project|layout)[\w-]*$", re.IGNORECASE)
_CMAKE_FILE_COPY = re.compile(r"\bfile\s*\(\s*COPY\s+(.*?)\s+DESTINATION\b")
_CMAKE_COPY_DIRECTORY = re.compile(r"-E\s+copy_directory(?:_if_different)?\s+(\"[^\"]*\"|\S+)")
_PY_COPYTREE = re.compile(r"\bcopytree\s*\(")
_SHELL_CP = re.compile(r"\bcp\s+((?:-[A-Za-z]+\s+)+)(\"[^\"]*\"|\S+)")
_PS_COPY = re.compile(r"\bCopy-Item\s+-Recurse\s+(\([^)]*\)|\S+)")
_CPP_COPY = re.compile(r"\b(?:copy_tree|copy_directory|std::filesystem::copy|fs::copy)\s*\(")
_RAW_COPY_ROOTS = ("engine", "tests", "cli", "tools/ci", "tools/gates", "tools/blender", "tools/android", "tools/stress", "tools/python")
_RAW_COPY_SKIP = ("tools/ci/check_test_layouts.py", "tools/ci/project_copy.py")
_HELPERS = "jage_copy_project (cmake/JageSyncProject.cmake), copy_project (tools/ci/project_copy.py) or jage::test::copy_project"
# (file, source) of a folder copy that stays raw: it cannot hold a project, a cache of one or a per-process file
RAW_FOLDER_COPIES = {
    ("cli/first_game.cmake", '"${_moved}/"'): "a game creator's whole-folder copy of a moved project after every program on it has ended: the copy under test, caches and preferences included",
    ("tools/gates/patch_gate.sh", '"$bin/player/runtime"'): "the player runtime the build laid out, hard-linked to change its runtime.json: engine binaries, no project",
    ("engine/player/tests/steam_ticket.py", 'fixture / "Runtime"'): "the C# sources of the Steam stand-in, copied to change one attribute: no project",
    ("engine/player/tests/cold_start.py", "LIBRARY"): "the engine's shader sources, copied to change their text: no project",
    ("engine/build/tests/animated_model.cmake", '"${_root}/generated/scenes/main/"'): "one scene's folder that jage scene generate wrote a line above, laid beside the project's own scenes, no project",
    ("engine/build/tests/build_and_run.cmake", '"${out}/shader-check-failed/"'): "the shader check's failure dump, written by a census that has ended",
    ("engine/weather/tests/rain_game.cmake", '"${CMAKE_CURRENT_LIST_DIR}/fixtures/rain_game/"'): "scene documents and a mesh laid over a copied project, which a project copy would empty first; no project of its own",
    ("engine/player/tests/authored_sources.py", 'pathlib.Path(template) / "scenes"'): "the scene documents of the project, never a cache",
    ("tools/ci/check_windows_fetch.py", 'work / "base"'): "a scratch git repository of one text file that the test makes itself, no project",
    ("tools/ci/check_apk.py", 'work / "project-a" / SHADER_CACHE'): "a warm shader-cache seed of a build that has ended, without PER_PROCESS_FILES",
    ("tools/ci/check_apk.py", 'work / "project-a" / gles'): "the GL pack's warm shader-cache seed of a build that has ended, without PER_PROCESS_FILES",
    ("tools/ci/check_apk.py", "src"): "the Android player runtime of each ABI, copied as built or placed in an install: engine binaries, no project",
    ("tools/ci/check_apk.py", "args.runtime"): "an Android player runtime as built, copied to rewrite its runtime.json identifier: engine binaries, no project",
    ("tools/ci/check_apk.py", 'root / "tests/testgame/android-java-library"'): "Java sources of the test library, no project",
    ("tools/ci/check_apk.py", 'root / "tests/testgame/android-java"'): "the test game's Android Java sources, placed as project/android, no project",
    ("engine/player/tests/steam_ticket.py", "src_runtime"): "the player runtime the build laid out, copied to rewrite its runtime.json: engine binaries, no project",
    ("engine/player/tests/steam_ticket.py", 'fixture / "Runtime"'): "three C# sources of the stand-in, copied to change their text: no project",
    ("engine/player/tests/steam_refusal.py", "src_runtime"): "the player runtime the build laid out, copied to rewrite its runtime.json: engine binaries, no project",
    ("engine/core/tests/module_fixture/run_fixture.cmake", '"${FIXTURE_DIR}/package/"'): "the fixture module's package, no project",
    ("engine/core/tests/module_fixture/run_fixture.cmake", '"${FIXTURE_DIR}/package_project"'): "a project file and its package lock from the source tree, which no engine opens there",
    ("engine/scripting/tests/csharp_other_build.py", "built"): "csharp/bin as the build laid it out, copied to change the layouts Jage.Runtime.dll was made for: engine libraries, no project",
    ("engine/scripting/tests/test_code_build.cpp", "p::normalize(path)"): "the generator output folder below obj/ that a built game's compile list names, no project",
    ("engine/scripting/tests/test_code_build.cpp", "p::join(from, e.name)"): "the recursion of that file's copy_tree into a subfolder of that output",
    ("engine/build/tests/test_engine_update.cpp", "built"): "a finished build or a player runtime the test wrote itself, changed as another engine would have left it: no project",
    ("engine/build/tests/test_engine_update.cpp", "sh_build"): "a finished build or a player runtime the test wrote itself, changed as another engine would have left it: no project",
    ("engine/build/tests/test_engine_update.cpp", "rt_v1"): "a finished build or a player runtime the test wrote itself, changed as another engine would have left it: no project",
    ("engine/build/tests/test_engine_update.cpp", "rt_same"): "a finished build or a player runtime the test wrote itself, changed as another engine would have left it: no project",
    ("engine/build/tests/test_engine_update.cpp", "JAGE_PLAYER_RUNTIME_DIR"): "the player runtime the build laid out, copied to change one shader: engine binaries, no project",
    ("engine/build/tests/test_engine_update.cpp", "src"): "the recursion of that file's copy_tree into a subfolder",
    ("tools/blender/test_return.py", 'opened["exchange"]'): "one bridge exchange (bridge.json and model.glb), copied to damage a file of it, no project",
    ("tools/ci/blender.sh", '"$MOUNT/Blender.app"'): "Blender from its disk image",
    ("tools/ci/windows-guest.sh", "(Join-Path $repo '@SHIP@')"): "the project of the guest's fresh checkout, copied before any build or test runs",
}


def _first_argument(text: str) -> str:
    depth, out = 0, []
    for ch in text:
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            if depth == 0:
                break
            depth -= 1
        elif ch == "," and depth == 0:
            break
        out.append(ch)
    return "".join(out).strip()


def _cmake_folder_source(source: str) -> bool:
    """A file(COPY) source is a folder when it ends with a slash or its last path element names a project or a layout."""
    bare = source.strip().strip("\"'")
    if bare.endswith(("/", "\\")):
        return True
    last = re.split(r"[/\\]", bare)[-1] if bare else ""
    return bool(_HOLDER_NAME.match(re.sub(r"[${}()\"' ]", "", last)))


def _is_test_script(rel: str) -> bool:
    name = rel.rsplit("/", 1)[-1]
    if rel in _RAW_COPY_SKIP or not rel.startswith(tuple(r + "/" for r in _RAW_COPY_ROOTS)):
        return False
    if rel.startswith("engine/") and "/tests/" not in rel:
        return False
    if rel.startswith("cli/"):
        return name.endswith(".cmake")
    if rel.endswith(".cpp"):
        return rel.startswith("tests/") or "/tests/" in rel
    return name == "CMakeLists.txt" or name.endswith((".cmake", ".py", ".sh"))


def folder_copies_in(rel: str, text: str) -> list[tuple[int, str]]:
    """Every folder copy of the file as (line, source)."""
    found: list[tuple[int, str]] = []
    cmake = rel.endswith((".cmake", "CMakeLists.txt"))
    for number, line in enumerate(text.splitlines(), 1):
        if line.strip().startswith(("#", "//")):
            continue
        sources: list[str] = []
        if cmake:
            for m in _CMAKE_FILE_COPY.finditer(line):
                sources.extend(s for s in re.findall(r"\"[^\"]*\"|\S+", m.group(1)) if _cmake_folder_source(s))
            sources.extend(m.group(1) for m in _CMAKE_COPY_DIRECTORY.finditer(line))
        elif rel.endswith(".py"):
            sources.extend(_first_argument(line[m.end():]) for m in _PY_COPYTREE.finditer(line))
        elif rel.endswith(".sh"):
            sources.extend(m.group(2) for m in _SHELL_CP.finditer(line) if re.search(r"[Rra]", m.group(1)))
            sources.extend(m.group(1) for m in _PS_COPY.finditer(line))
        elif rel.endswith(".cpp"):
            sources.extend(_first_argument(line[m.end():]) for m in _CPP_COPY.finditer(line) if not re.match(r"\s*(?:const\s+)?std::", line[m.end():]))
        found.extend((number, s) for s in sources)
    return found


def raw_copies_in(rel: str, text: str, allowed: dict[tuple[str, str], str] = RAW_FOLDER_COPIES, used: set[tuple[str, str]] | None = None) -> list[str]:
    findings: list[str] = []
    for number, source in folder_copies_in(rel, text):
        if (rel, source) in allowed:
            if used is not None:
                used.add((rel, source))
            continue
        findings.append(f"{rel}:{number}: a raw copy of a folder that can hold a project ({source}); copy it through {_HELPERS}, "
                        "or list it in RAW_FOLDER_COPIES of tools/ci/check_test_layouts.py with the reason it cannot hold one")
    return findings


def raw_project_copies(repo_root: pathlib.Path, allowed: dict[tuple[str, str], str] = RAW_FOLDER_COPIES) -> list[str]:
    findings: list[str] = []
    used: set[tuple[str, str]] = set()
    for root in _RAW_COPY_ROOTS:
        base = repo_root / root
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if not path.is_file():
                continue
            rel = path.relative_to(repo_root).as_posix()
            if not _is_test_script(rel):
                continue
            findings.extend(raw_copies_in(rel, path.read_text(encoding="utf-8", errors="replace"), allowed, used))
    for rel, source in sorted(set(allowed) - used):
        if rel in ("tools/ci/windows-guest.sh", "tools/ci/check_windows_fetch.py") and not (repo_root / rel).is_file() and not (repo_root / "tools/internal").is_dir():
            continue
        findings.append(f"{rel}: the listed raw copy of {source} is no longer there; take it off RAW_FOLDER_COPIES")
    return findings


# A test opens a window only where the run declares it may (manual 01, "Test windows"): every launch of a player or the editor in a
# test script names --offscreen, --headless, --server or --batch-mode, goes through a window helper, or is listed below with its reason.
_WINDOW_ROOTS = ("engine", "tests", "tools/ci", "tools/gates", "cli")
_WINDOW_SKIP = ("tools/ci/check_test_layouts.py", "tools/ci/test_windows.py", "tools/ci/check_ci_coverage.py")
_WINDOW_FLAGS = ("--offscreen", "--headless", "--server", "--batch-mode")
_WINDOW_FLAG_RE = re.compile(r"(?<![\w-])(?:--offscreen|--headless|--server|--batch-mode)(?![\w-])|--(?:platform|java)-report[\"']?,?\s+[\"']?exit\b")
_WINDOW_HELPERS = "jage_test_window_mode (cmake/JageTestWindows.cmake), cmake/test_window_run.cmake, window_mode() (tools/ci/test_windows.py) or jage::test::windows_allowed()"
_WINDOW_HELPER_RE = re.compile(r"\bjage_test_window_mode\b|test_window_run\.cmake|\bwindow_mode\s*\(|\bwindows_allowed\s*\(")
_JAGE_TOKEN = re.compile(r"^(?:\$\{_?(?:JAGE|jage)\}|\$<TARGET_FILE:jage>|jage)$")
_EXE_TOKEN = re.compile(r"\$\{(?:[A-Za-z0-9]*_)*(?:exe|EXE|player|PLAYER|client|CLIENT)\}")
# a player built by a CMake target: the player app, its drill, a laid-out game's executable (jage_player_layout's <TARGET>_exe)
_TARGET_PLAYER = re.compile(r"^(?:\$<TARGET_FILE:(?:jage_player_app|jage_player_drill|\w+_exe)>|jage_player_app|jage_player_drill|\w+_exe)$")
_CPP_SUBCOMMAND = re.compile(r"(?:\[\d*\]\s*=\s*|std::vector<[^>;]*>\s*\w+\s*=?\s*)\{\s*\"(?:play|editor|splash\"\s*,\s*\"play)\"[^{};]*\}")
_CPP_RUN_PROCESS = re.compile(r"\brun_process\s*\(")
_CPP_CREATE_WINDOW = re.compile(r"\bcreate_window\s*\(")
_CPP_PLAYER_OPTIONS = re.compile(r"\b(?:jage::)?(?:player|pl)::Options\s+(\w+)\s*;")
_NOT_A_LAUNCH = ("set", "list", "file", "string", "message", "function", "macro", "get_filename_component", "if", "elseif")
_GUI_VAR_READ = re.compile(r"ENV\{JAGE_GUI_TESTS\}|environ[^\n]*[\"']JAGE_GUI_TESTS[\"']|getenv\(\s*[\"']JAGE_GUI_TESTS[\"']|get_env\(\s*\"JAGE_GUI_TESTS\"")
_GUI_VAR_READERS = ("cmake/JageTestWindows.cmake", "tools/ci/test_windows.py", "engine/test/src/test.cpp")
# (file, the launch as the scan prints it) of a launch whose mode the scan cannot see, with where the mode comes from
WINDOW_LAUNCHES = {
    ("engine/core/tests/module_fixture/run_fixture.cmake", "${player}"): "the player refuses the unknown option while parsing, before a window",
    ("tests/testgame/web/page_tests.cpp", "const p::WindowId w = p::create_window({});"): "web-game attaches the page's existing canvas in headless Chrome (window_web.cpp, manual 04)",
    ("engine/player/tests/target_rate.cmake", "${JAGE} play"): "every call of play_paced() passes --offscreen or --headless",
    ("engine/player/tests/authored_sources.py", "[cli, 'play', str(project)]"): "run() adds RUN (--offscreen), and HEADLESS (--headless) where no device is",
    ("engine/player/tests/fatal_offscreen.py", "[exe, *args]"): "every run_case passes --offscreen, --headless or --server",
    ("engine/player/tests/input_devices.py", "[cli, 'play', project, *game, mode,"): "every call of play() passes --offscreen or --headless",
    ("engine/renderer/tests/test_quality.cpp", '[] = {"play", folder, "--set", "aa.msaa=3"}'): "jage play refuses the value with exit 2 while parsing, before a window",
    ("engine/renderer/tests/test_quality.cpp", '[] = {"play", folder, "--quality", "high"}'): "jage play refuses the unknown option with exit 2 while parsing, before a window",
    ("engine/editor/tests/test_quit.cpp", '[] = {"editor", dir.path(), "--log-stdout"'): "the test returns before it unless windows_allowed(): the quit event needs an editor with a window",
    ("engine/editor/tests/test_quit.cpp", '[] = {"editor", project, "--log-stdout"'): "the test returns before it unless windows_allowed(): the first painted frame needs a window",
    ("engine/player/tests/test_frame_host.cpp", "pl::Options refused;"): "the game's start gate refuses before the player makes a window; the cases check that window_created is absent and that the run ended refused",
    ("engine/platform/tests/test_hosted.cpp", "JAGE_CHECK(p::create_window(d) == 0);"): "the system has no hosted windows: create_window opens nothing and returns 0",
    ("engine/platform/tests/test_platform.cpp", "JAGE_CHECK(p::create_window(window) == 0);"): "in batch mode, set just before: create_window opens nothing and returns 0",
    ("engine/player/tests/window_fit.py", "[jage, 'play', copy, *more]"): "runs under tools/ci/virtual_display.py alone: an X server of its own on Linux, nobody's screen",
    ("tools/ci/full_package_walk.py", "[str(start), 'editor']"): "every step that starts with it passes --headless",
    ("cli/template_pair.py", "[jage, 'play', str(project), mode,"): "template_two_players() of cli/templates.cmake passes _mode of cli/template_steps.cmake: --offscreen or --headless",
    ("cli/template_pair.py", "[jage, 'play', str(join), mode,"): "template_two_players() of cli/templates.cmake passes _mode of cli/template_steps.cmake: --offscreen or --headless",
    ("engine/scripting/tests/csharp_other_build.py", "[player, '--game', 'cs', '--steps', '1']"): "jage_testgame_player, the test game's simulation runner: it has no window code",
    ("engine/scripting/tests/checks.cmake", "${PLAYER}"): "jage_testgame_player, the test game's simulation runner: it has no window code",
    ("tools/ci/macos-gui-test.sh", 'echo "\\"./$NAME\\" --frames 240'): "the GUI job's own script: its run sets JAGE_GUI_TESTS=1 in the console session",
    ("tools/ci/macos-gui-test.sh", 'echo "\\"$DIR/bin/jage\\" editor --frames '): "the GUI job's own script: its run sets JAGE_GUI_TESTS=1 in the console session",
}


def _is_window_script(rel: str) -> bool:
    if rel in _WINDOW_SKIP or not rel.startswith(tuple(r + "/" for r in _WINDOW_ROOTS)):
        return False
    if rel.startswith("engine/") and "/tests/" not in rel:
        return False
    name = rel.rsplit("/", 1)[-1]
    return name == "CMakeLists.txt" or name.endswith((".cmake", ".py", ".sh", ".cpp"))


def _cmake_calls(text: str) -> list[tuple[int, str, str]]:
    """Every CMake call as (line, command name, arguments) with comments left out and the arguments on one line."""
    clean = "\n".join(re.sub(r"(^|\s)#(?!\[).*$", r"\1", line) if not re.search(r"\"[^\"]*#[^\"]*\"", line) else line for line in text.splitlines())
    calls = []
    for m in re.finditer(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\(", clean):
        depth, i, quoted = 1, m.end(), False
        while depth and i < len(clean):
            ch = clean[i]
            if ch == "\\" and quoted:
                i += 2
                continue
            if ch == '"':
                quoted = not quoted
            elif not quoted:
                depth += {"(": 1, ")": -1}.get(ch, 0)
            i += 1
        calls.append((clean.count("\n", 0, m.start()) + 1, m.group(1), " ".join(clean[m.end():i - 1].split())))
    return calls


def _cmake_tokens(args: str) -> list[str]:
    return [t[1:-1] if t.startswith('"') and t.endswith('"') else t for t in re.findall(r'"(?:[^"\\]|\\.)*"|\S+', args)]


def _cmake_launches(rel: str, text: str) -> list[tuple[int, str, bool]]:
    calls = _cmake_calls(text)
    flag_vars: set[str] = set()
    while True:
        before = len(flag_vars)
        for _, name, args in calls:
            words = _cmake_tokens(args)
            if not words:
                continue
            target = words[1] if name == "list" and len(words) > 1 and words[0] in ("APPEND", "INSERT", "PREPEND") else words[0]
            rest = " ".join(words[1:])
            if name in ("set", "list", "foreach") and (_WINDOW_FLAG_RE.search(rest) or any("${" + v + "}" in rest for v in flag_vars)):
                flag_vars.add(target)
            if name == "jage_test_window_mode":
                flag_vars.add(target)
        if len(flag_vars) == before:
            break
    out = []
    for line, name, args in calls:
        words = _cmake_tokens(args)
        launch = None
        for i, w in enumerate(words[:-1] if name not in _NOT_A_LAUNCH else []):
            if _JAGE_TOKEN.match(w) and (words[i + 1] in ("play", "editor") or words[i + 1:i + 3] == ["splash", "play"]):
                launch = f"{w} {words[i + 1]}"
                break
            player_program = _EXE_TOKEN.search(w) is not None or _TARGET_PLAYER.match(w) is not None
            if player_program and not w.startswith("-D") and (words[i + 1].startswith("--") or (i > 0 and words[i - 1] == "COMMAND")):
                launch = w
                break
        if launch is None:
            continue
        ok = bool(_WINDOW_FLAG_RE.search(args) or _WINDOW_HELPER_RE.search(args) or any("${" + v + "}" in args for v in flag_vars))
        out.append((line, launch, ok))
    return out


def _python_launches(rel: str, text: str) -> list[tuple[int, str, bool]]:
    import ast
    try:
        tree = ast.parse(text)
    except SyntaxError:
        return []

    def flag_constant(node: ast.AST) -> bool:
        return any(isinstance(n, ast.Constant) and isinstance(n.value, str) and n.value in _WINDOW_FLAGS for n in ast.walk(node))

    flag_names: set[str] = set()
    while True:
        before = len(flag_names)
        for node in ast.walk(tree):
            if isinstance(node, ast.Assign) and (flag_constant(node.value) or any(isinstance(n, ast.Name) and n.id in flag_names for n in ast.walk(node.value))):
                flag_names.update(t.id for t in node.targets if isinstance(t, ast.Name))
        if len(flag_names) == before:
            break
    out = []
    for node in ast.walk(tree):
        if not isinstance(node, ast.List) or not node.elts:
            continue
        elts = node.elts
        words = [e.value if isinstance(e, ast.Constant) and isinstance(e.value, str) else None for e in elts]
        sub = (len(elts) > 1 and words[1] in ("play", "editor") and words[0] is None) or \
              (words[0] in ("play", "editor") and any(w is not None and w.startswith("--") for w in words))
        exe = isinstance(elts[0], ast.Name) and re.search(r"exe|player", elts[0].id, re.I) is not None \
            and any(isinstance(e, ast.Starred) or (w is not None and w.startswith("--")) for e, w in zip(elts, words))
        if not (sub or exe):
            continue
        shown = ast.unparse(node)
        ok = any(w in _WINDOW_FLAGS for w in words if w) or any(isinstance(n, ast.Name) and n.id in flag_names for n in ast.walk(node)) \
            or any(isinstance(n, ast.Call) and isinstance(n.func, ast.Name) and n.func.id == "window_mode" for n in ast.walk(node)) \
            or any(words[i:i + 2] in (["--platform-report", "exit"], ["--java-report", "exit"]) for i in range(len(words)))
        out.append((node.lineno, shown, ok))
    return out


def _cpp_launches(rel: str, text: str) -> list[tuple[int, str, bool]]:
    """A test that spawns jage play, the editor or a player: an argument list that starts with the subcommand, or run_process of a player."""
    out = []
    lines = text.splitlines()
    for m in _CPP_SUBCOMMAND.finditer(text):
        line = text.count("\n", 0, m.start()) + 1
        out.append((line, " ".join(m.group(0).split()), bool(_WINDOW_FLAG_RE.search(m.group(0)))))
    for m in _CPP_RUN_PROCESS.finditer(text):
        program = _first_argument(text[m.end():])
        if '"jage-player"' not in program and not re.search(r"\b\w*player\b", program):
            continue
        line = text.count("\n", 0, m.start()) + 1
        before = "\n".join(lines[max(0, line - 30):line])
        out.append((line, "run_process(" + " ".join(program.split()), bool(_WINDOW_FLAG_RE.search(before) or _WINDOW_HELPER_RE.search(before))))
    # a window the test opens itself: the helper in the 30 lines before
    for m in _CPP_CREATE_WINDOW.finditer(text):
        line = text.count("\n", 0, m.start()) + 1
        before = "\n".join(lines[max(0, line - 30):line])
        out.append((line, lines[line - 1].strip(), bool(_WINDOW_HELPER_RE.search(before))))
    # a player the test hosts itself: its options without a window or headless, or the helper deciding
    for m in _CPP_PLAYER_OPTIONS.finditer(text):
        name = m.group(1)
        use = re.compile(r"\bHost\b[^;]*\(\s*" + name + r"\s*\)|\bHost>\(\s*" + name + r"\s*\)|\brun\(\s*" + name + r"\b").search(text, m.end())
        if use is None:
            continue
        line = text.count("\n", 0, m.start()) + 1
        # between the declaration and the first run: no window, headless, the helper, or a report that ends before the game
        decided = re.compile(r"\b" + name + r"\.(?:window\s*=\s*(?:false|jage::test::windows_allowed\(\))|headless\s*=\s*true|(?:java|platform|tts)_report\s*=\s*\"exit\")")
        out.append((line, m.group(0), decided.search(text, m.start(), use.end()) is not None))
    return out


def _shell_launches(rel: str, text: str) -> list[tuple[int, str, bool]]:
    out = []
    pattern = re.compile(r"(?:\bjage|\$\{?JAGE\}?|\$\{?[A-Za-z_]*(?:EXE|exe|PLAYER|player|NAME)\}?)\\?\"?\s+(?:play|editor|--frames)\b")
    for number, line in enumerate(text.splitlines(), 1):
        if line.strip().startswith("#") or not pattern.search(line):
            continue
        out.append((number, line.strip(), bool(_WINDOW_FLAG_RE.search(line) or _WINDOW_HELPER_RE.search(line))))
    return out


def window_launches_in(rel: str, text: str, allowed: dict[tuple[str, str], str] = WINDOW_LAUNCHES, used: set[tuple[str, str]] | None = None) -> list[str]:
    """The launches of a player or the editor in one test script that may open a window undeclared, and private reads of the switch."""
    findings: list[str] = []
    if rel.endswith(".cpp"):
        launches = _cpp_launches(rel, text)
    elif rel.endswith(".py"):
        launches = _python_launches(rel, text)
    elif rel.endswith(".sh"):
        launches = _shell_launches(rel, text)
    else:
        launches = _cmake_launches(rel, text)
    for number, launch, ok in launches:
        if ok:
            continue
        key = next((k for k in allowed if k[0] == rel and launch.startswith(k[1])), None)
        if key is not None:
            if used is not None:
                used.add(key)
            continue
        findings.append(f"{rel}:{number}: a launch that can open a window without the run's declaration ({launch[:80]}); "
                        f"pass --offscreen, --headless, --server or --batch-mode, or decide through {_WINDOW_HELPERS}")
    if rel not in _GUI_VAR_READERS:
        for number, line in enumerate(text.splitlines(), 1):
            if _GUI_VAR_READ.search(line):
                findings.append(f"{rel}:{number}: reads JAGE_GUI_TESTS itself; decide through {_WINDOW_HELPERS}")
    return findings


def window_launches(repo_root: pathlib.Path, allowed: dict[tuple[str, str], str] = WINDOW_LAUNCHES) -> list[str]:
    findings: list[str] = []
    used: set[tuple[str, str]] = set()
    for root in _WINDOW_ROOTS:
        base = repo_root / root
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            rel = path.relative_to(repo_root).as_posix()
            if path.is_file() and _is_window_script(rel):
                findings.extend(window_launches_in(rel, path.read_text(encoding="utf-8", errors="replace"), allowed, used))
    for rel, launch in sorted(set(allowed) - used):
        findings.append(f"{rel}: the listed launch {launch} is no longer there; take it off WINDOW_LAUNCHES")
    return findings


def run_sync(cmake_exe: str, sync_script: pathlib.Path, src: pathlib.Path, dst: pathlib.Path) -> None:
    proc = subprocess.run([cmake_exe, f"-DSRC={src}", f"-DDST={dst}", "-P", str(sync_script)], capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(f"sync_project.cmake failed ({proc.returncode}): {proc.stdout}{proc.stderr}")


def self_test_project_copy(repo_root: pathlib.Path, cmake_exe: str, base: pathlib.Path) -> bool:
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    sys.dont_write_bytecode = True
    import project_copy  # noqa: E402

    src = base / "project"
    (src / "cache" / "derived").mkdir(parents=True)
    (src / "assets" / "sub").mkdir(parents=True)
    (src / "project.json").write_text('{"format":"jage-project","version":1,"name":"c"}\n', encoding="utf-8")
    (src / "assets" / "sub" / "a.txt").write_text("alpha\n", encoding="utf-8")
    (src / "cache" / "index.json").write_text("{}\n", encoding="utf-8")
    per_process = ["cache/derived/.hold-123-1.lock", "cache/derived/.holds.lock", "cache/derived/.jage-probe-123-2",
                   "assets/scene.json.tmp-123-3", "assets/sub/.hold-77-4.lock", "cache/derived/.trim.lock", "cache/derived/.used/aa-bb-123-0.done"]
    (src / "cache" / "derived" / ".used").mkdir()
    for rel in per_process:
        (src / rel).write_bytes(b"x")
    lock = src / "cache" / "derived" / ".hold-123-1.lock"
    if os.name != "nt":
        lock.chmod(0)  # another process's live lock on Windows cannot be read; unreadable models it here
    # a player layout below a folder named content: the executable, a runtime with a bin/ of its own, its project under content/
    lay = base / "content" / "layout"
    (lay / "content" / "cache" / "derived").mkdir(parents=True)
    (lay / "content" / "bin").mkdir(parents=True)
    (lay / "content" / "bin" / "Game.dll").write_bytes(b"g")
    (lay / "content" / "scenes").mkdir(parents=True)
    (lay / "dotnet" / "bin").mkdir(parents=True)
    (lay / "player").write_bytes(b"exe")
    (lay / "player.json").write_text("{}\n", encoding="utf-8")
    (lay / "dotnet" / "bin" / "host").write_bytes(b"h")
    (lay / "content" / "project.json").write_text('{"format":"jage-project","version":1,"name":"l"}\n', encoding="utf-8")
    (lay / "content" / "scenes" / "Main.scene.json").write_text("{}\n", encoding="utf-8")
    (lay / "content" / "cache" / "index.json").write_text("{}\n", encoding="utf-8")
    for rel in ("content/cache/derived/.hold-123-1.lock", "content/cache/derived/.holds.lock", "content/scenes/Main.scene.json.tmp-123-5"):
        (lay / rel).write_bytes(b"x")
    lay_lock = lay / "content" / "cache" / "derived" / ".hold-123-1.lock"
    if os.name != "nt":
        lay_lock.chmod(0)
    layout_files = ["content/project.json", "content/scenes/Main.scene.json", "dotnet/bin/host", "player", "player.json"]
    project = ["assets/sub/a.txt", "project.json"]
    script = base / "copy.cmake"
    script.write_text(f'include("{(repo_root / "cmake" / "JageSyncProject.cmake").as_posix()}")\n'
                      'jage_copy_project("${SRC}" "${DST}")\njage_copy_project("${SRC}" "${DST}-warm" WITH_CACHE)\n'
                      'jage_copy_project("${LAY}" "${DST}-layout" LAYOUT)\n', encoding="utf-8")
    try:
        cases = []
        proc = subprocess.run([cmake_exe, f"-DSRC={src.as_posix()}", f"-DDST={(base / 'cmake').as_posix()}", f"-DLAY={lay.as_posix()}", "-P", str(script)],
                              capture_output=True, text=True)
        if proc.returncode != 0:
            print(f"FAIL jage_copy_project failed ({proc.returncode}): {proc.stdout}{proc.stderr}")
            return False
        cases.append(("jage_copy_project LAYOUT", base / "cmake-layout", layout_files))
        project_copy.copy_project(lay, base / "python-layout", layout=True)
        cases.append(("copy_project layout", base / "python-layout", layout_files))
        cases.append(("jage_copy_project", base / "cmake", project))
        cases.append(("jage_copy_project WITH_CACHE", base / "cmake-warm", ["assets/sub/a.txt", "cache/index.json", "project.json"]))
        project_copy.copy_project(src, base / "python")
        cases.append(("copy_project", base / "python", project))
        project_copy.copy_project(src, base / "python-warm", with_cache=True)
        cases.append(("copy_project with_cache", base / "python-warm", ["assets/sub/a.txt", "cache/index.json", "project.json"]))
    finally:
        lock.chmod(0o600)
        lay_lock.chmod(0o600)
    for name, dst, want in cases:
        got = sorted(p.relative_to(dst).as_posix() for p in dst.rglob("*") if p.is_file())
        if got != want:
            print(f"FAIL {name} copied {got}, expected {want}")
            return False
    if not project_copy.project_copy_skips(".hold-8528-1.lock", False) or project_copy.project_copy_skips("hold.lock", False):
        print("FAIL project_copy_skips does not tell a hold lock from a project file")
        return False
    return True


def self_test_raw_copies() -> bool:
    raw = {
        "engine/x/tests/a.cmake": 'file(COPY "${PROJECT}/" DESTINATION "${_dir}/project")\nfile(COPY "${_dir}/project" DESTINATION x)\n'
                                  'file(COPY "${LAYOUT}/" DESTINATION "${_dir}")\nfile(COPY "${LAYOUT}" DESTINATION x)\n'
                                  'execute_process(COMMAND ${CMAKE_COMMAND} -E copy_directory "${PROJECT}" "${OUT}")\nfile(COPY "${build}/" DESTINATION "${_run}")\n',
        "engine/x/tests/b.py": 'shutil.copytree(project, copy)\nshutil.copytree(layout, built, symlinks=True)\n',
        "engine/x/tests/c.cpp": "    copy_tree(project, next);\n",
        "tools/gates/d.sh": 'cp -R "$LAYOUT" "$DIR/game"\ncp -a "$root/tests/testgame/project" "$work/project"\n',
        "tools/ci/e.sh": "Copy-Item -Recurse (Join-Path $repo 'game') (Join-Path $ship 'project')\n",
    }
    want = ["engine/x/tests/a.cmake:1", "engine/x/tests/a.cmake:2", "engine/x/tests/a.cmake:3", "engine/x/tests/a.cmake:4", "engine/x/tests/a.cmake:5",
            "engine/x/tests/a.cmake:6", "engine/x/tests/b.py:1", "engine/x/tests/b.py:2", "engine/x/tests/c.cpp:1", "tools/gates/d.sh:1",
            "tools/gates/d.sh:2", "tools/ci/e.sh:1"]
    clean = {
        "engine/x/tests/f.cmake": 'file(COPY "${FIXTURE}" DESTINATION x)\nfile(COPY "${SRC}/project.json" DESTINATION x)\nfile(COPY_FILE "${PROJECT}/a" b)\n'
                                  '# file(COPY "${PROJECT}/" DESTINATION x)\njage_copy_project("${LAYOUT}" "${_dir}" LAYOUT)\nfile(COPY "${out}/dump/" DESTINATION y)\n',
        "engine/x/tests/g.py": 'copy_project(layout, copy, layout=True)\nshutil.copy(project / "project.json", x)\nshutil.copytree(listed, x)\n',
        "engine/x/tests/h.cpp": "void copy_tree(const std::string& from, const std::string& to) {\n",
        "engine/x/src/i.cpp": "    copy_tree(project, next);\n",
        "engine/x/j.cmake": 'file(COPY "${PROJECT}/" DESTINATION x)\n',
        "tools/ci/k.sh": 'cp "$EXE" "$DIR/tests"\n',
    }
    allowed = {("engine/x/tests/f.cmake", '"${out}/dump/"'): "a dump", ("engine/x/tests/g.py", "listed"): "listed",
               ("engine/x/tests/gone.py", "stale"): "a copy no longer there"}
    used: set[tuple[str, str]] = set()
    found = [f for rel, text in {**raw, **clean}.items() if _is_test_script(rel) for f in raw_copies_in(rel, text, allowed, used)]
    got = [f.split(": ", 1)[0] for f in found]
    if got != want:
        print(f"FAIL raw folder copies found {got}, expected {want}")
        return False
    if not all("jage_copy_project" in f and "RAW_FOLDER_COPIES" in f for f in found):
        print(f"FAIL a raw folder copy's message names both ways, a helper or the list with a reason: {found[:1]}")
        return False
    if set(allowed) - used != {("engine/x/tests/gone.py", "stale")}:
        print(f"FAIL the listed raw copies seen are {sorted(used)}")
        return False
    return True


def self_test_window_launches(repo_root: pathlib.Path, cmake_exe: str, base: pathlib.Path) -> bool:
    bad = {
        "engine/x/tests/a.cmake": 'execute_process(COMMAND "${_dir}/${EXE}" --frames 30 --size 320x180\n    OUTPUT_VARIABLE _out)\n'
                                  'execute_process(COMMAND ${CMAKE_COMMAND} -E env A=1 "${JAGE}" play "${P}" --frames 3)\n'
                                  'step("jage editor" "${_jage}" editor "${_game}" --frames 2)\nif("$ENV{JAGE_GUI_TESTS}" STREQUAL "1")\nendif()\n',
        "engine/x/tests/CMakeLists.txt": "add_test(NAME x.y COMMAND jage play ${p} --frames 1)\n",
        "engine/x/tests/b.py": 'subprocess.run([cli, "play", project, "--frames", "5"])\nsubprocess.run([client_exe, "--frames", "5"])\n'
                               'flag = os.environ.get("JAGE_GUI_TESTS")\n',
        "tools/ci/c.sh": '"$JAGE" play "$P" --frames 3\n',
        "engine/x/tests/d.cpp": '    if (p::get_env("JAGE_GUI_TESTS", v)) return;\n',
        "engine/x/tests/i.cpp": '    const std::string_view args[] = {"play", project, "--frames", "3"};\n'
                                '    JAGE_CHECK(jage::test::run_process(p::join(dir, "jage-player"), none, r));\n',
        "engine/y/tests/CMakeLists.txt": "add_test(NAME y.z COMMAND $<TARGET_FILE:jage_player_app> --frames 3)\nadd_test(NAME y.w COMMAND jage_testgame_built_exe --frames 3)\n",
        "engine/x/tests/k.cpp": '    const p::WindowId w = p::create_window(d);\n    pl::Options o;\n    o.frames = 3;\n    pl::Host game(o);\n',
        "engine/x/tests/l.cmake": 'execute_process(COMMAND "${_client}" --frames 3)\n',
    }
    want = ["engine/x/tests/a.cmake:1", "engine/x/tests/a.cmake:3", "engine/x/tests/a.cmake:4", "engine/x/tests/a.cmake:5",
            "engine/x/tests/CMakeLists.txt:1", "engine/x/tests/b.py:1", "engine/x/tests/b.py:2", "engine/x/tests/b.py:3", "tools/ci/c.sh:1",
            "engine/x/tests/d.cpp:1", "engine/x/tests/i.cpp:1", "engine/x/tests/i.cpp:2", "engine/y/tests/CMakeLists.txt:1",
            "engine/y/tests/CMakeLists.txt:2", "engine/x/tests/k.cpp:1", "engine/x/tests/k.cpp:2", "engine/x/tests/l.cmake:1"]
    clean = {
        "engine/x/tests/e.cmake": 'include(JageTestWindows.cmake)\njage_test_window_mode(_mode)\nexecute_process(COMMAND "${_dir}/${EXE}" ${_mode} --frames 30)\n'
                                  'set(_clip --offscreen)\nexecute_process(COMMAND "${_player}" ${_clip} --frames 5)\nset(_modes --headless)\n'
                                  'foreach(_m ${_modes})\n    execute_process(COMMAND "${JAGE}" play "${P}" ${_m} --frames 5)\nendforeach()\n'
                                  'execute_process(COMMAND "${_dir}/${EXE}" --platform-report exit)\nmessage(FATAL_ERROR "jage play did not play")\n'
                                  'set(_x "${_exe}" --frames 3)\n# execute_process(COMMAND "${JAGE}" play "${P}")\n'
                                  'execute_process(COMMAND "${JAGE}" serve "${P}" --frames 3)\n',
        "engine/x/tests/CMakeLists.txt": "add_test(NAME x.z COMMAND ${CMAKE_COMMAND} -P ${JAGE_ROOT}/cmake/test_window_run.cmake -- $<TARGET_FILE:jage> play ${p} --frames 1)\n",
        "engine/x/tests/f.py": 'RUN = ["--offscreen", "--frames", "3"]\nsubprocess.run([cli, "play", p, *RUN])\nsubprocess.run([exe, *window_mode(), "--frames", "3"])\n'
                               'subprocess.run([cli, "play", listed])\nROWS = [("play", "--accept-code")]\nsubprocess.run([sys.executable, script])\n',
        "tools/ci/g.sh": '"$JAGE" play "$P" --offscreen --frames 3\n',
        "engine/x/src/h.cmake": 'execute_process(COMMAND "${JAGE}" play "${P}" --frames 3)\n',
        "engine/test/src/test.cpp": '    if (p::get_env("JAGE_GUI_TESTS", v)) return;\n',
        "engine/x/tests/j.cpp": '    const std::string_view args[] = {"editor", root, "--headless"};\n    r = s.run("run.replay", obj({{"play", j::Value(true)}}));\n'
                                '    std::vector<std::string_view> a = {"--offscreen"};\n    JAGE_CHECK(jage::test::run_process(player, a, r));\n',
        "engine/x/tests/m.cpp": '    if (!jage::test::windows_allowed()) return;\n    const p::WindowId w = p::create_window(d);\n    pl::Options o;\n    o.window = false;\n'
                                '    pl::Host game(o);\n    pl::Options r;\n    r.java_report = "exit";\n    JAGE_CHECK(pl::run(r) == 0);\n',
        "engine/x/tests/n.cmake": 'execute_process(COMMAND "${_client}" --headless --frames 3)\n',
        "engine/z/tests/CMakeLists.txt": "add_test(NAME z.y COMMAND ${CMAKE_COMMAND} -DPLAYER=$<TARGET_FILE:jage_testgame_built_exe> -P x.cmake)\n"
                                         "add_test(NAME z.w COMMAND $<TARGET_FILE:jage_player_app> --server --frames 3)\n",
    }
    allowed = {("engine/x/tests/f.py", "[cli, 'play', listed]"): "listed", ("engine/x/tests/gone.py", "[exe, *gone]"): "a launch no longer there"}
    used: set[tuple[str, str]] = set()
    got: list[str] = []
    for files in (bad, clean):
        for rel, text in files.items():
            if _is_window_script(rel):
                got += [f.split(": ", 1)[0] for f in window_launches_in(rel, text, allowed, used)]
    if sorted(got) != sorted(want):
        print(f"FAIL window launches found {sorted(got)}, expected {sorted(want)}")
        return False
    if set(allowed) - used != {("engine/x/tests/gone.py", "[exe, *gone]")}:
        print(f"FAIL the listed window launches seen are {sorted(used)}")
        return False
    # the CMake helper and its -P front: --offscreen without the switch, nothing with it, the program's exit code passed through
    probe = base / "probe.cmake"
    probe.write_text('cmake_language(EXIT 77)\n', encoding="utf-8")
    for value, want_mode in (("", "--offscreen"), ("1", "")):
        env = {k: v for k, v in os.environ.items() if k != "JAGE_GUI_TESTS"}
        if value:
            env["JAGE_GUI_TESTS"] = value
        mode_script = base / "mode.cmake"
        mode_script.write_text(f'include("{(repo_root / "cmake" / "JageTestWindows.cmake").as_posix()}")\njage_test_window_mode(_m)\nmessage("mode=[${{_m}}]")\n', encoding="utf-8")
        r = subprocess.run([cmake_exe, "-P", str(mode_script)], capture_output=True, text=True, env=env)
        said = "JAGE_GUI_TESTS=1 declares" if value else "JAGE_GUI_TESTS is not 1"
        if r.returncode != 0 or f"mode=[{want_mode}]" not in r.stderr or said not in r.stderr:
            print(f"FAIL jage_test_window_mode with JAGE_GUI_TESTS={value!r}: {r.returncode} {r.stdout}{r.stderr}")
            return False
        r = subprocess.run([cmake_exe, "-P", str(repo_root / "cmake" / "test_window_run.cmake"), "--", cmake_exe, "-P", str(probe)], capture_output=True, text=True, env=env)
        if r.returncode != 77 or said not in r.stderr:
            print(f"FAIL test_window_run.cmake with JAGE_GUI_TESTS={value!r} did not pass the exit code 77 through: {r.returncode} {r.stdout}{r.stderr}")
            return False
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    import test_windows  # noqa: E402
    saved = os.environ.pop("JAGE_GUI_TESTS", None)
    try:
        offscreen = test_windows.window_mode()
        os.environ["JAGE_GUI_TESTS"] = "1"
        windowed = test_windows.window_mode()
    finally:
        os.environ.pop("JAGE_GUI_TESTS", None)
        if saved is not None:
            os.environ["JAGE_GUI_TESTS"] = saved
    if offscreen != ["--offscreen"] or windowed != []:
        print(f"FAIL window_mode() gave {offscreen} without the switch and {windowed} with it")
        return False
    return True


def self_test_vanishing_folder(base: pathlib.Path) -> bool:
    layout = base / "vanishing-layout"
    (layout / "assets").mkdir(parents=True)
    (layout / "assets" / "a.txt").write_text("alpha\n", encoding="utf-8")
    gone = layout / "cache" / "derived" / "gone"
    gone.mkdir(parents=True)
    (gone / "entry.bin").write_bytes(b"x")
    removed: list[pathlib.Path] = []

    def remove_once(listed: pathlib.Path) -> None:
        if not removed and listed == layout:
            shutil.rmtree(layout / "cache")
            removed.append(listed)

    try:
        got = sorted(layout_files(layout, remove_once))
    except OSError as error:
        print(f"FAIL the layout walk stops on a folder removed while it reads: {error!r}")
        return False
    if not removed or got != ["assets/a.txt"]:
        print(f"FAIL the layout walk over a removed cache folder: removed={bool(removed)} got={got}")
        return False
    return True


def self_test(repo_root: pathlib.Path, cmake_exe: str, jage_exe: str | None) -> bool:
    sync_script = repo_root / "cmake" / "sync_project.cmake"
    has_git = shutil.which("git") is not None
    with isolated_git(), temp_dir("test-layouts") as tmp:
        base = pathlib.Path(tmp)
        # 1. Git repository with tracked files and gitignored cache/ (skipped quietly when git is not installed)
        if has_git:
            repo = base / "repo"
            proj = repo / "project"
            (proj / "assets").mkdir(parents=True)
            (proj / "project.json").write_text('{"format":"jage-project","version":1,"name":"t"}\n', encoding="utf-8")
            (proj / "assets" / "a.txt").write_text("alpha\n", encoding="utf-8")
            (proj / ".gitignore").write_text("cache/\n", encoding="utf-8")
            for cmd in (["git", "init", "-q"], ["git", "config", "user.email", "t@example.com"],
                        ["git", "config", "user.name", "Test"], ["git", "add", "."],
                        ["git", "-c", "commit.gpgsign=false", "commit", "-q", "-m", "init"]):
                subprocess.run(cmd, cwd=repo, check=True, capture_output=True)
            (proj / "cache" / "derived").mkdir(parents=True)
            (proj / "cache" / "index.json").write_text('{"version":1}\n', encoding="utf-8")
            (proj / "cache" / "derived" / "blob").write_bytes(b"1234")
            (proj / "untracked.tmp").write_text("stale\n", encoding="utf-8")

            dst = base / "layout"
            run_sync(cmake_exe, sync_script, proj, dst)
            extra = layout_untracked(proj, dst)
            if extra:
                print(f"FAIL git sync copied untracked files: {extra}")
                return False
            if not (dst / "project.json").is_file() or not (dst / "assets" / "a.txt").is_file():
                print("FAIL git sync missed tracked files")
                return False

            # 2. Untracked file planted in layout must be caught by layout_untracked, then removed by re-sync
            (dst / "cache" / "derived").mkdir(parents=True)
            (dst / "cache" / "index.json").write_text('{"stale":true}\n', encoding="utf-8")
            (dst / "stale.txt").write_text("old\n", encoding="utf-8")
            caught = layout_untracked(proj, dst)
            if caught != ["cache/index.json", "stale.txt"]:
                print(f"FAIL layout_untracked did not catch planted files: {caught}")
                return False
            run_sync(cmake_exe, sync_script, proj, dst)
            if layout_untracked(proj, dst) or (dst / "cache").exists() or (dst / "stale.txt").exists():
                print("FAIL re-sync did not remove stale files and empty cache directory")
                return False

            # 2b. A newly tracked file in git appears on the next build-time sync without reconfiguring
            (proj / "assets" / "added.txt").write_text("new\n", encoding="utf-8")
            subprocess.run(["git", "add", "project/assets/added.txt"], cwd=repo, check=True, capture_output=True)
            run_sync(cmake_exe, sync_script, proj, dst)
            if not (dst / "assets" / "added.txt").is_file() or layout_untracked(proj, dst):
                print("FAIL build-time sync did not pick up newly tracked file")
                return False
        else:
            print("test_layouts self-test: git unavailable, skipping git-worktree sub-cases")

        # 3. Source archive without .git: both sync_project.cmake and check_layouts take the fallback quietly
        archive_repo = base / "archive-repo"
        archive = archive_repo / "tests" / "testgame" / "project"
        (archive / "assets" / "sub" / "cache").mkdir(parents=True)
        (archive / ".vscode").mkdir()
        (archive / "assets" / "__pycache__").mkdir()
        (archive / "scratch").mkdir()
        (archive / "project.json").write_text('{"format":"jage-project","version":1,"name":"a"}\n', encoding="utf-8")
        (archive / ".gitignore").write_text("cache/\nscratch/\n*.bak\n", encoding="utf-8")
        (archive / "assets" / "b.txt").write_text("beta\n", encoding="utf-8")
        (archive / "assets" / "sub" / "keep.txt").write_text("keep\n", encoding="utf-8")
        (archive / "cache").mkdir()
        (archive / "cache" / "index.json").write_text("{}\n", encoding="utf-8")
        (archive / "assets" / "sub" / "cache" / "nested.bin").write_bytes(b"1")
        (archive / "builds").mkdir()
        (archive / "builds" / "out.bin").write_bytes(b"0")
        (archive / ".vscode" / "settings.json").write_text("{}\n", encoding="utf-8")
        (archive / "assets" / "__pycache__" / "m.pyc").write_bytes(b"0")
        (archive / "assets" / "leftover.pyc").write_bytes(b"0")
        (archive / "assets" / "editor.swp").write_bytes(b"0")
        (archive / "assets" / "solution.suo").write_bytes(b"0")
        (archive / "assets" / "._appledouble").write_bytes(b"0")
        (archive / "scratch" / "temp.txt").write_text("x\n", encoding="utf-8")
        (archive / "assets" / "old.bak").write_text("bak\n", encoding="utf-8")
        (archive / ".DS_Store").write_bytes(b"0")
        (archive / "notes.tmp").write_text("x\n", encoding="utf-8")
        archive_build = base / "archive-build"
        dst_arch = archive_build / "player" / "testgame" / "content"
        run_sync(cmake_exe, sync_script, archive, dst_arch)
        got = sorted(p.relative_to(dst_arch).as_posix() for p in dst_arch.rglob("*") if p.is_file())
        if got != [".gitignore", "assets/b.txt", "assets/sub/keep.txt", "project.json"]:
            print(f"FAIL archive fallback copied unexpected files: {got}")
            return False
        arch_findings, arch_used_git = check_layouts(archive_repo, archive_build)
        if arch_used_git or arch_findings:
            print(f"FAIL check_layouts in git-less tree failed clean layout: used_git={arch_used_git} findings={arch_findings}")
            return False
        (dst_arch / "cache").mkdir()
        (dst_arch / "cache" / "index.json").write_text("{}\n", encoding="utf-8")
        (dst_arch / "stale.tmp").write_text("x\n", encoding="utf-8")
        arch_dirty, _ = check_layouts(archive_repo, archive_build)
        if len(arch_dirty) != 1 or "player/testgame/content/stale.tmp" not in arch_dirty[0]:
            print(f"FAIL check_layouts in git-less tree did not catch exactly the planted stale.tmp: {arch_dirty}")
            return False
        (dst_arch / "stale.tmp").unlink()

        # 3a. A player's runtime output under each layout project's cache/ passes
        layouts = (dst_arch, archive_build / "player" / "testgame-project")
        for layout in layouts:
            (layout / "cache" / "derived" / "c0").mkdir(parents=True, exist_ok=True)
            (layout / "cache" / "derived" / "c0" / "0123abcd").write_bytes(b"0")
            (layout / "cache" / "derived" / ".hold-123-1.lock").write_bytes(b"")
            (layout / "cache" / "derived" / ".holds.lock").write_bytes(b"")
        runtime_findings, _ = check_layouts(archive_repo, archive_build)
        if runtime_findings:
            print(f"FAIL check_layouts failed runtime output under a layout project's cache/: {runtime_findings}")
            return False

        # 3b. A stray untracked file outside the layout project's cache/ still fails and is named
        (dst_arch / "stray.txt").write_text("x\n", encoding="utf-8")
        (dst_arch / "assets" / "cache").mkdir(parents=True, exist_ok=True)
        (dst_arch / "assets" / "cache" / "nested.bin").write_bytes(b"0")
        stray_findings, _ = check_layouts(archive_repo, archive_build)
        expected_stray = ["player/testgame/content/assets/cache/nested.bin", "player/testgame/content/stray.txt"]
        if [f.split(":", 1)[0] for f in stray_findings] != expected_stray:
            print(f"FAIL check_layouts did not name exactly the stray files outside cache/: {stray_findings}")
            return False

        # 3c. Archive fallback on a git-less copy built from the tracked/wanted list of tests/testgame/project matches exactly
        real_proj = repo_root / "tests" / "testgame" / "project"
        wanted_real, _ = wanted_files(real_proj)
        expected_real = sorted(wanted_real)
        real_archive = base / "testgame-archive"
        for rel in expected_real:
            src_f = real_proj / rel
            dst_f = real_archive / rel
            dst_f.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src_f, dst_f)
        (real_archive / "cache" / "derived").mkdir(parents=True, exist_ok=True)
        (real_archive / "cache" / "index.json").write_text("{}\n", encoding="utf-8")
        (real_archive / "assets" / "cache").mkdir(parents=True, exist_ok=True)
        (real_archive / "assets" / "cache" / "nested.tmp").write_bytes(b"0")
        (real_archive / ".vscode").mkdir(exist_ok=True)
        (real_archive / ".vscode" / "settings.json").write_text("{}\n", encoding="utf-8")
        (real_archive / "__pycache__").mkdir(exist_ok=True)
        (real_archive / "__pycache__" / "x.pyc").write_bytes(b"0")
        (real_archive / "._project.json").write_bytes(b"0")
        dst_real = base / "layout-real-archive"
        run_sync(cmake_exe, sync_script, real_archive, dst_real)
        got_real = sorted(p.relative_to(dst_real).as_posix() for p in dst_real.rglob("*") if p.is_file())
        if got_real != expected_real or layout_untracked(real_archive, dst_real):
            print(f"FAIL archive fallback on tests/testgame/project differs:\n  got={got_real}\n  expected={expected_real}")
            return False

        # 4. jage assets / jage library import refuse a non-project folder without creating cache/ or assets.manifest.json
        if jage_exe:
            nonproj = base / "non-project"
            nonproj.mkdir()
            for args in (["assets", "scan"], ["assets", "status"], ["assets", "prune"]):
                res = subprocess.run([jage_exe, *args], cwd=nonproj, capture_output=True, text=True)
                if res.returncode == 0 or "not a JAGE project" not in res.stdout:
                    print(f"FAIL jage {' '.join(args)} did not refuse non-project folder: rc={res.returncode} out={res.stdout!r}")
                    return False
            if list(nonproj.iterdir()):
                print(f"FAIL refused jage assets commands wrote into non-project folder: {list(nonproj.iterdir())}")
                return False
            # even with a stale assets.manifest.json present, missing project.json is still refused
            (nonproj / "assets.manifest.json").write_text('{"version":1,"entries":[]}\n', encoding="utf-8")
            res = subprocess.run([jage_exe, "assets", "scan"], cwd=nonproj, capture_output=True, text=True)
            if res.returncode == 0 or (nonproj / "cache").exists() or (nonproj / "assets").exists():
                print(f"FAIL jage assets scan wrote into non-project folder with stale manifest: rc={res.returncode}")
                return False

        # 5. The project copy helpers leave out cache/ and every per-process file of a project and of a layout's content/
        # the same below base paths whose characters mean something to a regular expression or a glob
        for parent in ("plain", "Paren(x)+Plus", "Br[a]ck{1}.$^"):
            if not self_test_project_copy(repo_root, cmake_exe, base / parent / "copy"):
                print(f"FAIL the project copy helpers below a base path named {parent}")
                return False

        # 6. A raw copy of a folder that can hold a project (a project, a fixture, a layout) fails and names its file and line
        if not self_test_raw_copies():
            return False

        # 7. A launch of a player or the editor (CMake, Python, shell, C++, a CMake target) that can open a window undeclared fails and names its file and line
        if not self_test_window_launches(repo_root, cmake_exe, base):
            return False

        # 8. A folder of a layout that a running player removes while the walk reads it (its cache/) is left out, never an error
        if not self_test_vanishing_folder(base):
            return False

    print("test_layouts self-test passed")
    return True


def main() -> int:
    if len(sys.argv) >= 4 and sys.argv[1] == "--self-test":
        repo_root = pathlib.Path(sys.argv[2]).resolve()
        cmake_exe = sys.argv[3]
        jage_exe = str(pathlib.Path(sys.argv[4]).resolve()) if len(sys.argv) > 4 else None
        return 0 if self_test(repo_root, cmake_exe, jage_exe) else 1
    if len(sys.argv) != 3:
        print("usage: check_test_layouts.py <repo_root> <build_root> | --self-test <repo_root> <cmake> [jage]")
        return 2
    findings, used_git = check_layouts(pathlib.Path(sys.argv[1]).resolve(), pathlib.Path(sys.argv[2]).resolve())
    findings += raw_project_copies(pathlib.Path(sys.argv[1]).resolve())
    findings += window_launches(pathlib.Path(sys.argv[1]).resolve())
    for f in findings:
        print(f)
    if not findings:
        if used_git:
            print("test layouts: tracked files only")
        else:
            print("test layouts: archive fallback files only (git unavailable or tree untracked)")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
