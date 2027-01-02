#!/usr/bin/env python3
r"""The usage of every `jage` command names the options its parser reads, and only those (manual 02, `jage/core/command.hpp`).

docs/api/cli.md and `jage <command> --help` print the usage string of the command's JAGE_COMMAND. Each command parses its own arguments by
comparing them with string literals, so nothing ties the two together except this check. For each command of `jage help` it reads the sources:
  - the handler of the command's JAGE_COMMAND, every function of its file the handler names (transitively), and the functions of the other files of
    the same engine directory that it calls or takes the address of and that only one of those files defines (a parser kept in run.cpp, the shared
    option helpers) are scanned for the string literals of the form "--option"; a member or local named like such a function leads nowhere;
  - EXTRA_SOURCES lists the files of other directories (and the handler's C# converter) that one command's parser lives in;
  - BARE_ACCESSORS lists the commands that read "name" for --name through a map (vfx, vfxgraph), BARE_LISTS the functions whose string arguments are such names;
  - every option literal found must appear in the command's usage (`jage <command> --help`), unless ACCEPTED explains why not;
  - the usage may repeat an argument (`[--x <y>]...`) but never stands in for arguments with a bare `...`;
  - every --option the usage names must be one of those literals, so a usage cannot keep an option its parser lost; a command that shares a file or
    a directory with others is held to its own handler, the functions it reaches and its EXTRA_SOURCES, not to the options of its neighbours;
  - every ACCEPTED entry must suppress a literal the scan found, so an entry cannot outlive its reason;
  - the usage names no option the command refuses: no literal of an array named k...Refused (kServeRefused; a bare name counts as --name) that the
    handler or a function it reaches names, and no option of an ACCEPTED entry whose reason begins with "refused:";
  - every `usage: jage <command> ...` string a handler prints for itself names only options of that command's usage and has no bare `...` either.
The scan is static: an option the parser builds from pieces or reads through a table of its own is not seen, and a literal that is no option of the
command (a flag handed to a program it starts, a CSS property) or an option the command refuses is listed in ACCEPTED with its reason. A command added
to the build needs no entry as long as its parser compares plain literals. Usage: check_cli_usage.py <repository root> <jage executable> [--developer <jage-dev>] [module source directory]...: a module's
commands (JAGE_MODULE_DIRS, registered outside the engine tree) are read from its directory and their findings printed, not failed. Exit 1 and one line per finding otherwise.
check_cli_usage.py --self-test runs the scan and the refusal rule on sources of its own, without a jage executable."""
import collections
import os
import pathlib
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_temp import temp_dir  # noqa: E402

KEYWORDS = {"if", "for", "while", "switch", "catch", "sizeof", "return", "else", "do", "alignof", "decltype", "static_assert", "noexcept", "operator", "requires"}
OPTION = re.compile(r"^--[a-z0-9][a-z0-9-]*$")
OPTION_IN_TEXT = re.compile(r"--[a-z0-9][a-z0-9-]*")
BARE_ELLIPSIS = re.compile(r"(^|[ \[|])\.\.\.($|[ \]|])")
REFUSED_ARRAY = re.compile(r"^k\w*Refused$")
BARE_NAME = re.compile(r"^[a-z][a-z0-9-]*$")

# files that hold a part of the command's parser and that its handler does not name
EXTRA_SOURCES = {
    "assets": ["engine/player/src/derive_ahead.cpp"],
    "net": ["engine/replication/src/commands.cpp"],
    "world": ["engine/sim/src/snapshot.cpp", "engine/editor/src/world_audit_panel.cpp"],
    "sequence": ["engine/editor/src/sequence_render.cpp", "engine/sequencer/src/bench.cpp"],
    "weather": ["engine/weather/src/render_commands.cpp", "engine/streaming/src/cloud_ground.cpp"],
    "terrain": ["engine/terrain/src/render_commands.cpp"],
    "impostor": ["engine/renderer/tests/scenes/impostor_scene.cpp"],
    "nav": ["engine/navigation/src/nav_bake_command.cpp"],
    "vegetation": ["engine/vegetation/src/render_commands.cpp"],
    "physics": ["engine/physics/src/project_materials.cpp"],
}
# commands whose parser stores "--name" as "name" and reads it with these accessors
BARE_ACCESSORS = {"vfx": {"get", "has"}, "vfxgraph": {"get", "has"}}
# commands with a function whose string arguments are all the bare names of the options a subcommand reads (vfx and vfxgraph refuse)
BARE_LISTS = {"vfx": {"refuse"}, "vfxgraph": {"refuse"}}
# (command, option) -> why the usage need not name a literal of the command's sources
ACCEPTED = {
    ("seal", "--assess"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--check-signature"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--context"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--deep"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--display"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--find"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--force"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--generate-entitlement-der"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--identifier"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--keychain"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--keychain-profile"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--options"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--output-format"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--payload-files"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--sign"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--strict"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--timeout"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--timestamp"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--type"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--verify"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("seal", "--wait"): "an argument of the Apple tools (codesign, spctl, security, notarytool, stapler) that jage seal runs through engine/build/src/codesign, not an option of jage seal",
    ("tool", "--capture"): "an option of Jage.Runtime's ToolRunner that run_tools passes, not of jage tool",
    ("tool", "--result"): "an option of Jage.Runtime's ToolRunner that run_tools passes, not of jage tool",
    ("tool", "--run"): "an option of Jage.Runtime's ToolRunner that run_tools passes (jage tool run takes the name as its argument)",
    ("script", "--profile-child"): "the token of the editor's play recorder, which the editor passes to the build it starts for Play, not an option for a caller",
    ("build", "--nologo"): "a flag of the MSVC build the command starts, not an option of jage build",
    ("build", "--audio-device"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--device"): "an option of the android and ios exporters, one of the platform's options that jage build --help lists; the command writes it into the line it suggests",
    ("build", "--batch-mode"): "an option of the built player the shader check plays, not of jage build",
    ("build", "--fixed-hz"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--frames"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--input"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--offscreen"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--glyph-list"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--left-out"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--list-only"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--forms-only"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--pipeline-ceiling"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--pipeline-list"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--scene"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--shader-census"): "an option of the jage play run of the shader census and of the built player the check plays, not of jage build",
    ("build", "--shader-requests"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--tier"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--test-scene"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--target-limits"): "an option of the jage play run of the shader census, not of jage build",
    ("build", "--platform-family"): "an option of the jage play run of the shader census, not of jage build",
    ("jobs", "--jobs"): "the global option of every command, which cli/src/main.cpp takes out before any command parses (manual 05, Pool size); jobs info names it as the source of an override",
    ("mcp", "--json"): "an option of `jage settings`: the MCP server reads it in that command's line to keep the call in the editor's process (asks_running_game), not an option of jage mcp",
    ("mcp", "--session"): "an option of `jage settings`: the MCP server reads it in that command's line to keep the call in the editor's process (asks_running_game), not an option of jage mcp",
    ("edit", "--json"): "an option of `jage settings`: Session::run checks an MCP call as the server does and reads it in that command's line (asks_running_game), not an option of jage edit",
    ("edit", "--session"): "an option of `jage settings`: Session::run checks an MCP call as the server does and reads it in that command's line (asks_running_game), not an option of jage edit",
    ("editor", "--json"): "an option of `jage settings`: Session::run checks an MCP call as the server does and reads it in that command's line (asks_running_game), not an option of jage editor",
    ("editor", "--session"): "an option of `jage settings`: Session::run checks an MCP call as the server does and reads it in that command's line (asks_running_game), not an option of jage editor",
    ("editor-restart", "--json"): "an option of `jage settings`: Session::run checks an MCP call as the server does and reads it in that command's line (asks_running_game), not an option of jage editor-restart",
    ("editor-restart", "--session"): "an option of `jage settings`: Session::run checks an MCP call as the server does and reads it in that command's line (asks_running_game), not an option of jage editor-restart",
    ("editor", "--state"): "an option of `jage editor-restart`, with which an editor that restarts starts its starter, not an option of jage editor",
    ("editor-restart", "--state"): "the starter's own start, which a restarting editor makes with the file it wrote, not an option for a caller",
    ("editor-restart", "--check"): "the question of a restarting editor to the engine it is to start, whether that one knows this command, not an option for a caller",
    ("new", "--json"): "an option of `jage settings`: Session::run checks an MCP call as the server does and reads it in that command's line (asks_running_game), not an option of jage new",
    ("new", "--session"): "an option of `jage settings`: Session::run checks an MCP call as the server does and reads it in that command's line (asks_running_game), not an option of jage new",
    ("project", "--session"): "an option of `jage settings`: Session::run checks an MCP call as the server does and reads it in that command's line (asks_running_game), not an option of jage project",
    ("package", "--bare"): "an argument of the git commands a git source starts (engine/build/src/package_git.cpp)",
    ("package", "--batch"): "an argument of the git commands a git source starts (engine/build/src/package_git.cpp)",
    ("package", "--end-of-options"): "an argument of the git commands a git source starts (engine/build/src/package_git.cpp)",
    ("package", "--file"): "an argument of the git commands a git source starts (engine/build/src/package_git.cpp)",
    ("package", "--force"): "an argument of the git commands a git source starts (engine/build/src/package_git.cpp)",
    ("package", "--get"): "an argument of the git commands a git source starts (engine/build/src/package_git.cpp)",
    ("package", "--list"): "an argument of the git commands a git source starts (engine/build/src/package_git.cpp)",
    ("package", "--no-includes"): "an argument of the git commands a git source starts (engine/build/src/package_git.cpp)",
    ("package", "--no-recurse-submodules"): "an argument of the git commands a git source starts (engine/build/src/package_git.cpp)",
    ("package", "--no-tags"): "an argument of the git commands a git source starts (engine/build/src/package_git.cpp)",
    ("package", "--prune"): "an argument of the git commands a git source starts (engine/build/src/package_git.cpp)",
    ("package", "--quiet"): "an argument of the git commands a git source starts (engine/build/src/package_git.cpp)",
    ("package", "--verify"): "an argument of the git commands a git source starts (engine/build/src/package_git.cpp)",
    ("scene", "--name-only"): "an argument of the git command `jage scene diff --git` starts",
    ("vfx", "--set"): "an option of `jage vfxgraph`, whose Args::unknown the scan reaches by the name of the one jage vfx calls",
    ("ui", "--jage-scroller-mode"): "a CSS custom property of the markup, not an argument",
    ("ui", "--jage-credits-speed"): "a CSS custom property of the credits page, not an argument",
    ("play", "--accept-code"): "refused: only jage serve admits clients of another game code (manual 27, Protocol version)",
    ("play", "--accept-build"): "refused: only jage serve admits clients of another engine build (manual 27, Protocol version)",
    ("annotate", "--compare"): "a word of the message about --async-loads (engine/player/src/run.cpp, validate_load_options), which the recapture's run shares, not an option of jage annotate",
    ("annotate", "--server"): "a word of the message about --async-loads (engine/player/src/run.cpp, validate_load_options), which the recapture's run shares, not an option of jage annotate",
    ("annotate", "--shader-census"): "a word of the message about --async-loads (engine/player/src/run.cpp, validate_load_options), which the recapture's run shares, not an option of jage annotate",
    ("annotate", "--shader-requests"): "a word of the message about --async-loads (engine/player/src/run.cpp, validate_load_options), which the recapture's run shares, not an option of jage annotate",
    ("annotate", "--write-reference"): "a word of the message about --async-loads (engine/player/src/run.cpp, validate_load_options), which the recapture's run shares, not an option of jage annotate",
    ("play", "--server"): "a word of the message about --async-loads (engine/player/src/run.cpp, validate_load_options), an option of a built player, not of jage play",
    ("serve", "--net-correction-log"): "refused: a served game has no client world whose corrections it could log (manual 27, Correction attribution)",
    ("serve", "--present"): "refused: serve has no window and presents no world (manual 26, Presented world)",
    ("serve", "--screenshot"): "refused: serve has no window, graphics device or audio",
    ("serve", "--splash"): "refused: serve has no window, graphics device or audio",
    ("serve", "--no-splash"): "refused: serve has no window, graphics device or audio",
    ("serve", "--full-splash"): "refused: serve has no window, graphics device or audio",
    ("serve", "--prewarm"): "refused: serve has no graphics device to make pipelines on",
    ("serve", "--no-prewarm"): "refused: serve has no graphics device to make pipelines on",
    ("serve", "--pacing"): "refused: serve has no display to pace its frames to",
    ("serve", "--pacing-trace"): "refused: serve has no display to pace its frames to",
    ("serve", "--late-input"): "refused: serve has no display to pace its frames to",
    ("serve", "--frame-rate-policy"): "refused: serve has no display to pace its frames to",
    ("serve", "--size"): "refused: serve has no window, graphics device or audio",
    ("serve", "--fullscreen"): "refused: serve has no window, graphics device or audio",
    ("serve", "--windowed"): "refused: serve has no window, graphics device or audio",
    ("serve", "--long-frames"): "refused: serve has no window, graphics device or audio",
    ("serve", "--vsync"): "refused: serve has no window, graphics device or audio",
    ("serve", "--low-dpi"): "refused: serve has no window, graphics device or audio",
    ("serve", "--loading-screen"): "refused: serve has no window, graphics device or audio",
    ("serve", "--cover"): "refused: serve has no window, graphics device or audio",
    ("serve", "--dpi-scale"): "refused: serve has no window, graphics device or audio",
    ("serve", "--drawable-scale"): "refused: serve has no window, graphics device or audio",
    ("serve", "--safe-area"): "refused: serve has no window, graphics device or audio",
    ("serve", "--hardware-test"): "refused: serve has no window, graphics device or audio",
    ("serve", "--hardware-test-consent"): "refused: serve has no window, graphics device or audio",
    ("serve", "--auto-tier"): "refused: serve has no graphics device to measure",
    ("serve", "--safe-insets"): "refused: serve has no window, graphics device or audio",
    ("serve", "--async-loads"): "refused: serve has no window, graphics device or audio",
    ("serve", "--native-input"): "refused: serve has no window",
    ("serve", "--offscreen"): "refused: serve has no window, graphics device or audio",
    ("serve", "--host-window"): "refused: serve has no window, graphics device or audio",
    ("serve", "--opaque-overdraw"): "refused: serve has no window, graphics device or audio",
    ("serve", "--cover-displays"): "refused: serve has no window, graphics device or audio",
    ("serve", "--headless"): "refused: serve is headless already and has no graphics device or audio",
    ("serve", "--serial"): "refused: serve has no render thread",
    ("serve", "--set"): "refused: serve has no renderer",
    ("serve", "--tier"): "refused: serve has no renderer",
    ("serve", "--render-setting"): "refused: serve has no renderer",
    ("serve", "--change-tier"): "refused: serve has no graphics device to change a quality tier on",
    ("serve", "--change-key"): "refused: serve has no graphics device to change a quality key on",
    ("serve", "--cut-camera"): "refused: serve has no renderer",
    ("serve", "--title"): "refused: serve has no window",
    ("serve", "--role"): "refused: a dedicated server writes the server folder (manual 04, Role folders)",
    ("serve", "--audio-device"): "refused: serve has no window, graphics device or audio",
    ("serve", "--audio-capture"): "refused: serve has no window, graphics device or audio",
    ("serve", "--tts"): "refused: serve has no window, graphics device or audio",
    ("serve", "--shader-census"): "refused: serve has no renderer",
    ("serve", "--list-only"): "refused: serve has no renderer",
    ("serve", "--forms-only"): "refused: serve has no renderer",
    ("serve", "--pipeline-ceiling"): "refused: serve has no renderer",
    ("serve", "--device-table"): "refused: serve has no renderer",
    ("serve", "--pass-times"): "refused: serve has no renderer",
    ("serve", "--gpu-frame-times"): "refused: serve has no graphics device",
    ("serve", "--ar-background"): "refused: serve has no renderer",
    ("serve", "--ar-capture"): "refused: serve runs no camera, so no AR session to record",
    ("serve", "--ar-capture-images"): "refused: serve runs no camera, so no AR session to record",
    ("serve", "--ar-focus"): "refused: serve runs no camera",
    ("serve", "--ar-max-exposure-ms"): "refused: serve runs no camera",
    ("serve", "--ar-camera-image"): "refused: serve runs no camera",
    ("serve", "--ar-replay"): "refused: serve runs no camera",
    ("serve", "--ar-markers"): "refused: serve runs no camera",
    ("serve", "--ar-marker-list"): "refused: serve runs no camera",
    ("serve", "--ar-marker-budget"): "refused: serve runs no camera",
    ("serve", "--ar-marker-cost"): "refused: serve runs no camera",
    ("serve", "--ar-marker-legacy"): "refused: serve runs no camera",
    ("serve", "--ar-route"): "refused: serve runs no camera",
    ("serve", "--test-scene"): "refused: serve has no renderer",
    ("serve", "--target-limits"): "refused: serve has no renderer",
    ("serve", "--device-class"): "refused: serve has no graphics device",
    ("serve", "--capability-off"): "refused: serve has no renderer",
    ("serve", "--test-scene-image"): "refused: serve has no renderer",
    ("serve", "--compare"): "refused: serve draws no picture to compare; the check of the output paths, shared with jage play, names it",
    ("serve", "--write-reference"): "refused: serve draws no picture to store; the check of the output paths, shared with jage play, names it",
    ("serve", "--shader-requests"): "refused: serve has no renderer; the check of the output paths, shared with jage play, names it",
    ("serve", "--pipeline-list"): "refused: serve has no graphics device; the check of the output paths, shared with jage play, names it",
    ("serve", "--glyph-list"): "refused: serve draws no UI text; the check of the output paths, shared with jage play, names it",
    ("serve", "--record-loads"): "refused: the list places a player's assets in the packs; the check of the output paths, shared with jage play, names it",

    ("serve", "--world-stage"): "refused: serve has no renderer",
    ("serve", "--validation"): "refused: serve has no graphics device",
    ("serve", "--record"): "refused: serve has no graphics device to record",
    ("serve", "--record-size"): "refused: serve has no graphics device to record",
    ("serve", "--record-fps"): "refused: serve has no graphics device to record",
    ("serve", "--record-seconds"): "refused: serve has no graphics device to record",
    ("serve", "--record-audio"): "refused: serve has no graphics device to record",
    ("serve", "--record-hud"): "refused: serve has no graphics device to record",
    ("serve", "--platform-family"): "refused: serve has no renderer",
    ("serve", "--present-times"): "refused: serve has no graphics device",
    ("serve", "--stream"): "refused: a streamed world is the client residency and draws through the renderer serve has not (manual 26, Streamed worlds)",
    ("serve", "--stream-read-delay-ms"): "refused: it slows the reads of a streamed world, which serve refuses (manual 26, Streamed worlds)",
    ("serve", "--spawn-hold"): "refused: it limits a streamed world's spawn hold, and serve refuses the streamed world (manual 26, The spawn hold)",
    ("serve", "--content-origin"): "refused: content releases from an origin are a client build's; a server's zones take theirs (manual 26, Content patches)",
    ("serve", "--frame-budget-ms"): "refused: it is the presented frame's budget, from the display's rate, and serve presents no frame (manual 26, Builds in play)",
    ("serve", "--development"): "refused: serve has no window, graphics device or annotation overlay (manual 26, Development annotations)",
    ("serve", "--annotate-hotkey"): "refused: serve has no window or annotation overlay (manual 26, Development annotations)",
    ("serve", "--annotate-dir"): "refused: serve has no window or annotation overlay (manual 26, Development annotations)",
    ("serve", "--watch"): "refused: serve runs no editor-style hot reload of loose particle assets (manual 26, jage play --watch)",
    ("loc", "--jage-scroller-mode"): "a theme variable a UI document's scroll views read, reached through the names begin, end and move that ui::Drag shares with the standard library",
    ("loc", "--jage-credits-speed"): "a CSS custom property of the credits page, reached as --jage-scroller-mode is",
    **{(command, option): "an argument of the code editor that ide_launch starts with a script, not an option of jage " + command
       for command in ("edit", "editor", "editor-restart", "mcp", "new", "project") for option in ("--goto", "--line", "--column")},
    **{(command, option): "a colour of the editor's style sheet that the Roads window reads, not an option of jage " + command
       for command in ("edit", "editor", "editor-restart", "mcp", "new", "project") for option in ("--fg-dim", "--line-strong")},
    **{("canvas-bench", option): "a literal of the editor's windows and its MCP server, reached through the name begin_frame that the graphics device shares with the Game view"
       for option in ("--goto", "--line", "--column", "--fg-dim", "--line-strong", "--json", "--session")},
}


def lex(text):
    """(kind, value) tokens of C++ or C#: comments and preprocessor lines dropped, string literals unescaped enough to compare"""
    toks = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c.isspace():
            i += 1
        elif text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
        elif c == "#":
            j = i
            while j < n and text[j] != "\n":
                j += 2 if text[j] == "\\" and j + 1 < n else 1
            i = j
        else:
            raw = re.match(r'(?:u8|u|U|L)?R"([^()\\ ]{0,16})\(', text[i:i + 24])
            if raw:
                end = text.find(")" + raw.group(1) + '"', i + raw.end())
                end = n if end < 0 else end
                toks.append(("str", text[i + raw.end():end]))
                i = end + len(raw.group(1)) + 2
            elif c == '"' or (c in "uUL" and text.startswith('"', i + 1)) or text.startswith('u8"', i):
                j = text.index('"', i) + 1
                start = j
                while j < n and text[j] != '"':
                    j += 2 if text[j] == "\\" else 1
                toks.append(("str", text[start:j]))
                i = j + 1
            elif c == "'":
                j = i + 1
                while j < n and text[j] != "'":
                    j += 2 if text[j] == "\\" else 1
                toks.append(("chr", text[i:j + 1]))
                i = j + 1
            else:
                m = re.match(r"[A-Za-z_]\w*", text[i:]) or re.match(r"\d[\w.']*", text[i:])
                if m:
                    toks.append(("id" if text[i].isalpha() or text[i] == "_" else "num", m.group(0)))
                    i += m.end()
                else:
                    toks.append(("p", c))
                    i += 1
    return toks


def usage_literals(toks):
    """the string literals that begin with `usage: jage `, adjacent literals joined"""
    found, i = [], 0
    while i < len(toks):
        if toks[i][0] != "str":
            i += 1
            continue
        j, text = i, ""
        while j < len(toks) and toks[j][0] == "str":
            text += toks[j][1]
            j += 1
        if text.startswith("usage: jage "):
            found.append(text.replace("\\n", "\n").replace('\\"', '"').replace("\\\\", "\\"))
        i = j
    return found


def matching(toks, i, open_, close):
    depth = 0
    for j in range(i, len(toks)):
        if toks[j] == ("p", open_):
            depth += 1
        elif toks[j] == ("p", close):
            depth -= 1
            if depth == 0:
                return j
    return len(toks) - 1


def functions(toks):
    """name -> [(first, last) token index of each definition's body]"""
    defs = collections.defaultdict(list)
    for i, (kind, value) in enumerate(toks):
        if kind != "id" or value in KEYWORDS or i + 1 >= len(toks) or toks[i + 1] != ("p", "("):
            continue
        if i > 0 and toks[i - 1] in (("p", "."), ("p", ">")):
            continue
        j = matching(toks, i + 1, "(", ")") + 1
        while j < len(toks) and toks[j][0] == "id" and toks[j][1] in ("const", "noexcept", "override", "final"):
            j += 1
        if j + 1 < len(toks) and toks[j] == ("p", "-") and toks[j + 1] == ("p", ">"):
            while j < len(toks) and toks[j] not in (("p", "{"), ("p", ";")):
                j += 1
        if j < len(toks) and toks[j] == ("p", "{"):
            defs[value].append((j, matching(toks, j, "{", "}")))
    return defs


def registrations(toks):
    """The verb handlers of CommandPart and the main handlers of JAGE_COMMAND, JAGE_COMMAND_MORE and JAGE_COMMAND_HELP."""
    found = []
    for i, tok in enumerate(toks):
        part = tok == ("id", "CommandPart")
        if not part and tok not in (("id", "JAGE_COMMAND"), ("id", "JAGE_COMMAND_MORE"), ("id", "JAGE_COMMAND_HELP")):
            continue
        left, right = ("{", "}") if part else ("(", ")")
        if i + 2 < len(toks) and toks[i + 1] == ("p", left) and toks[i + 2][0] == "str":
            close = matching(toks, i + 1, left, right)
            args, current, depth = [], [], 0
            for t in toks[i + 2:close]:
                depth += (t in (("p", "("), ("p", "{"))) - (t in (("p", ")"), ("p", "}")))
                if t == ("p", ",") and depth == 0:
                    args.append(current)
                    current = []
                else:
                    current.append(t)
            args.append(current)
            handler = [v for k, v in args[3 if part else 4] if k == "id"][-1]
            if handler != "nullptr":
                found.append((args[0][0][1], handler))
    return found


def refused_arrays(toks):
    """name -> the options of every array `kXRefused[] = {...}`: its "--option" literals, a bare name as --name"""
    found = {}
    for i, (kind, value) in enumerate(toks):
        if kind != "id" or not REFUSED_ARRAY.match(value) or toks[i + 1:i + 3] != [("p", "["), ("p", "]")]:
            continue
        j = i + 3
        while j < len(toks) and toks[j] not in (("p", "{"), ("p", ";")):
            j += 1
        if j < len(toks) and toks[j] == ("p", "{"):
            found[value] = {t[1] if t[1].startswith("--") else "--" + t[1] for t in toks[j + 1:matching(toks, j, "{", "}")]
                            if t[0] == "str" and (OPTION.match(t[1]) or BARE_NAME.match(t[1]))}
    return found


class Sources:
    """the lexed sources (path -> tokens, functions, refused arrays) and their functions by engine directory"""

    def __init__(self, files, directory, root):
        self.files, self.directory, self.root = files, directory, root
        self.index = collections.defaultdict(lambda: collections.defaultdict(list))
        for path, (toks, defs, arrays) in files.items():
            for name in defs:
                self.index[directory(path)][name].append(path)

    def scan(self, path, start, bare=None, lists=None, whole=()):
        """option literals of the functions reachable from `start` (None: the whole file) and of `whole` files, and the options of the refused
        arrays they name: option -> (array, path)"""
        if start is not None and start not in self.files[path][1]:
            sites = self.index[self.directory(path)].get(start, [])
            if len(sites) == 1:
                path = sites[0]
        found, refused, seen, work = set(), {}, set(), [(path, start)]
        for extra in whole:
            work.append((self.root / extra, None))
        while work:
            p, f = work.pop()
            if (p, f) in seen or p not in self.files:
                continue
            seen.add((p, f))
            toks, defs, arrays = self.files[p]
            if f is None:
                for array, options in arrays.items():
                    refused.update({o: (array, p) for o in options})
            spans = [(0, len(toks) - 1)] if f is None else defs.get(f, [])
            for a, b in spans:
                for k in range(a, b + 1):
                    kind, value = toks[k]
                    if kind == "str" and OPTION.match(value):
                        if 2 <= k < b and toks[k - 2:k] == [("id", "theme_colour"), ("p", "(")] and toks[k + 1] == ("p", ")"):
                            continue
                        found.add(value)
                    elif kind == "str" and bare and k >= 2 and toks[k - 1] == ("p", "(") and toks[k - 2][1] in bare and BARE_NAME.match(value):
                        found.add("--" + value)
                    elif kind == "id" and lists and value in lists and k + 1 < len(toks) and toks[k + 1] == ("p", "("):
                        found |= {"--" + t[1] for t in toks[k + 2:matching(toks, k + 1, "(", ")")] if t[0] == "str" and BARE_NAME.match(t[1])}
                    elif kind == "id" and f is not None:
                        if value in arrays:
                            refused.update({o: (value, p) for o in arrays[value]})
                        elif value in defs:
                            work.append((p, value))
                        elif len(self.index[self.directory(p)].get(value, [])) == 1 and (toks[k + 1] == ("p", "(") or toks[k - 1] == ("p", "&")):
                            work.append((self.index[self.directory(p)][value][0], value))
        return found, refused


def refused_in_usage(name, usage, refused, accepted, relative):
    """one finding per option the usage names that the command refuses: an option of its refused arrays or of an ACCEPTED "refused:" entry"""
    out = []
    for option in sorted(set(OPTION_IN_TEXT.findall(usage))):
        if option in refused:
            array, path = refused[option]
            out.append("%s: the usage names %s, which the command refuses (%s in %s)" % (name, option, array, pathlib.PurePath(relative(path)).as_posix()))
        elif accepted.get((name, option), "").startswith("refused:"):
            out.append("%s: the usage names %s, which the command refuses (ACCEPTED: %s)" % (name, option, accepted[(name, option)]))
    return out


def self_test():
    source = """
constexpr std::string_view kToolRefused[] = {"--window", "--stream"};
constexpr std::string_view kOtherRefused[] = {"--size"};
constexpr std::string_view kRefused[] = {"keystore-pass"};
constexpr float kRefusedSeconds = 0.6f;
bool parse(std::string_view a) { return a == "--frames" || a == "--stream" || a == "--size"; }
int cmd_tool(std::span<const std::string_view> args) {
    if (std::find(std::begin(kToolRefused), std::end(kToolRefused), args[0]) != std::end(kToolRefused)) return 2;
    return parse(args[0]) ? 0 : 2;
}
int cmd_other(std::span<const std::string_view> args) { return parse(args[0]) ? 0 : 2; }
struct Job { Refused refused() const { return {kRefused, "a password is never an argument"}; } };
int cmd_export(std::span<const std::string_view> args) { Job j; return j.refused().size() + (args[0] == "--keystore-pass-env"); }
JAGE_COMMAND("tool", "x", "t", "[--frames N] [--stream <world>]", &cmd_tool, None);
JAGE_COMMAND("other", "x", "o", "[--frames N] [--stream <world>] [--size WxH]", &cmd_other, None);
JAGE_COMMAND("export", "x", "e", "[--keystore-pass-env <variable>]", &cmd_export, None);
"""
    path = pathlib.Path("engine/x/src/commands.cpp")
    toks = lex(source)
    arrays = refused_arrays(toks)
    assert arrays == {"kToolRefused": {"--window", "--stream"}, "kOtherRefused": {"--size"}, "kRefused": {"--keystore-pass"}}, arrays
    sources = Sources({path: (toks, functions(toks), arrays)}, lambda p: "engine/x", pathlib.Path("."))
    found, refused = sources.scan(path, "cmd_tool")
    assert found == {"--stream", "--frames", "--size"} and set(refused) == {"--window", "--stream"}, (found, refused)
    found, refused = sources.scan(path, "cmd_other")
    assert refused == {}, refused
    found, refused = sources.scan(path, "cmd_export")
    assert set(refused) == {"--keystore-pass"}, refused
    rel = lambda p: p
    red = refused_in_usage("tool", "[--frames N] [--stream <world> [--stream-read-delay-ms D]]", sources.scan(path, "cmd_tool")[1], {}, rel)
    assert red == ["tool: the usage names --stream, which the command refuses (kToolRefused in engine/x/src/commands.cpp)"], red
    windows = refused_in_usage("tool", "[--stream <world>]", sources.scan(path, "cmd_tool")[1], {}, lambda p: pathlib.PureWindowsPath("engine", "x", "src", "commands.cpp"))
    assert windows == ["tool: the usage names --stream, which the command refuses (kToolRefused in engine/x/src/commands.cpp)"], windows
    assert refused_in_usage("tool", "[--frames N] [--stream-read-delay-ms D]", sources.scan(path, "cmd_tool")[1], {}, rel) == []
    assert refused_in_usage("other", "[--frames N] [--stream <world>] [--size WxH]", sources.scan(path, "cmd_other")[1], {}, rel) == []
    red = refused_in_usage("export", "[--keystore-pass <p>]", sources.scan(path, "cmd_export")[1], {}, rel)
    assert red == ["export: the usage names --keystore-pass, which the command refuses (kRefused in engine/x/src/commands.cpp)"], red
    accepted = {("other", "--size"): "refused: no window", ("other", "--frames"): "an option of a program it starts"}
    red = refused_in_usage("other", "[--frames N] [--size WxH]", {}, accepted, rel)
    assert red == ["other: the usage names --size, which the command refuses (ACCEPTED: refused: no window)"], red
    helper, device = pathlib.Path("engine/x/src/helper.cpp"), pathlib.Path("engine/x/src/device.cpp")
    texts = {path: source,
             helper: "int read_size(std::string_view a) { return a == \"--size\"; }\n"
                     "int run_device(std::string_view a) { return a == \"--device\"; }\n",
             device: "struct Prefs { int run_device = 0; };\n"
                     "int cmd_size(std::string_view a) { Prefs p; return p.run_device + read_size(a); }\n"
                     "bool cmd_view(std::string_view a) { theme_colour(\"--audio-zone\"); return a == \"--view\"; }\n"
                     "int cmd_hook(std::string_view a) { return call(&run_device, a); }\n"}
    files = {}
    for p, text in texts.items():
        t = lex(text)
        files[p] = (t, functions(t), refused_arrays(t))
    across = Sources(files, lambda p: "engine/x", pathlib.Path("."))
    parts = lex('CommandPart{"tool", "size", "[--size N]", &x::read_size, {.values = "size"}};')
    assert registrations(parts) == [("tool", "read_size")], registrations(parts)
    assert across.scan(device, "read_size")[0] == {"--size"}
    assert across.scan(device, "cmd_view")[0] == {"--view"}
    found = across.scan(device, "cmd_size")[0]
    assert found == {"--size"}, found
    found = across.scan(device, "cmd_hook")[0]
    assert found == {"--device"}, found
    print("check_cli_usage self-test: a function of another file the handler calls or takes the address of is read, a member named like it is not; "
          "a refused array the handler reaches, a bare refused name and a \"refused:\" entry in a usage found; "
          "an array of another command, an option sharing a refused prefix and a kRefusedSeconds constant pass")
    return 0


def main():
    if sys.argv[1:] == ["--self-test"]:
        return self_test()
    with temp_dir("cli-usage") as scratch:
        root, modules = pathlib.Path(sys.argv[1]).resolve(), sys.argv[3:]
        developer = None
        if modules[:1] == ["--developer"]:
            developer, modules = os.path.abspath(modules[1]), modules[2:]
        status = check(root, os.path.abspath(sys.argv[2]), str(scratch), modules, False)
        if developer:
            status |= check(root, developer, str(scratch), modules, True)
        return status


def check(root, jage, scratch, module_dirs, developer):
    program = "jage-dev" if developer else "jage"
    accepted = dict(ACCEPTED)
    if not developer:
        for option in ("--test-scene", "--test-scene-image", "--world-stage"):
            accepted[("play", option)] = "refused: requires a linked test stage"
    findings = []
    suppressed = set()
    batch = dict(os.environ, JAGE_BATCH="1")  # no window and no dialog opens, whatever a command does
    run = lambda *a: subprocess.run([jage, *a], capture_output=True, text=True, errors="replace", stdin=subprocess.DEVNULL, cwd=scratch, env=batch).stdout
    names = [m.group(1) for m in (re.match(r"^  (\S+)\s+", line) for line in run("help").splitlines()) if m]
    if len(names) < 10:
        print("jage help listed %d commands" % len(names))
        return 1
    usages = {}
    for name in names:
        lines = run(name, "--help").splitlines()
        prefix = "usage: " + program + " " + name
        usages[name] = lines[0][len(prefix):].strip() if lines and lines[0].startswith(prefix) else None
        if usages[name] is None:
            findings.append("%s: jage %s --help prints no usage line (tools/ci/check_cli_help.py)" % (name, name))

    # the engine's sources, then each module's: a source belongs to the base it lies under
    modules = [pathlib.Path(m).resolve() for m in module_dirs]
    bases = {}
    for path in list((root / "engine").rglob("*.cpp")) + list((root / "cli").rglob("*.cpp")):
        bases[path] = root
    for module in modules:
        for path in module.rglob("*.cpp"):
            bases[path] = module
    files = {}
    for path in sorted(bases):
        parts = path.relative_to(bases[path]).parts
        scene = developer and parts[2:4] == ("tests", "scenes")
        if path.exists() and (scene or not {"tests", "bench"} & set(parts)):
            toks = lex(path.read_text(encoding="utf-8", errors="replace"))
            files[path] = (toks, functions(toks), refused_arrays(toks))

    def relative(path):
        base = bases.get(path, root)
        return path.relative_to(base) if base == root else pathlib.Path(base.name) / path.relative_to(base)

    def directory(path):
        parts = relative(path).parts
        return "/".join(parts[:2])

    handlers = collections.defaultdict(list)
    for path, (toks, defs, arrays) in files.items():
        for command, handler in registrations(toks):
            if (path, handler) not in handlers[command]:
                handlers[command].append((path, handler))
    sources = Sources(files, directory, root)

    for name in names:
        if usages.get(name) is None:
            continue
        if name not in handlers:
            findings.append("%s: no JAGE_COMMAND registration in engine/, cli/ or a module directory given" % name)
            continue
        parsed, refused = set(), {}
        for path, handler in handlers[name]:
            options, arrays = sources.scan(path, handler, BARE_ACCESSORS.get(name), BARE_LISTS.get(name), EXTRA_SOURCES.get(name, []))
            parsed.update(options)
            refused.update(arrays)
        findings += refused_in_usage(name, usages[name], refused, accepted, relative)
        named = set(re.findall(OPTION_IN_TEXT, usages[name]))
        if BARE_ELLIPSIS.search(usages[name]):
            findings.append("%s: the usage stands in for arguments with a bare ... instead of naming them" % name)
        for option in sorted(parsed - named):
            if (name, option) in accepted:
                suppressed.add((name, option))
            else:
                findings.append("%s: the parser reads %s, the usage does not name it (%s)" % (name, option, relative(path)))
        for option in sorted(named - parsed):
            findings.append("%s: the usage names %s, which neither its handler (%s) nor the functions it reaches compare" % (name, option, relative(path)))
    for (name, option), reason in accepted.items():
        if name in usages and usages[name] is not None and option in re.findall(OPTION_IN_TEXT, usages[name]):
            if not reason.startswith("refused:"):
                findings.append("%s: ACCEPTED lists %s (%s) but the usage names it now" % (name, option, reason))
        elif (name, option) not in suppressed:
            findings.append("%s: ACCEPTED lists %s (%s) but the parser reads no such literal the usage leaves out: remove the entry" % (name, option, reason))

    # the usage lines a handler prints for itself are held to the registry's usage
    for path, (toks, defs, arrays) in files.items():
        for text in usage_literals(toks):
            words = text[len("usage: jage "):].split()
            command = words[0] if words else ""
            if usages.get(command) is None:
                continue
            where = "%s: %s prints %r" % (command, relative(path), text[:60])
            if BARE_ELLIPSIS.search(text):
                findings.append("%s, which stands in for arguments with a bare ..." % where)
            for option in sorted(set(re.findall(OPTION_IN_TEXT, text)) - set(re.findall(OPTION_IN_TEXT, usages[command]))):
                findings.append("%s, which names %s: the usage of jage %s does not" % (where, option, command))

    # a module's commands are the module's to hold (its parsers may span its own directories): reported, never failing the engine's check
    in_module = {name for name, entries in handlers.items() if any(bases.get(p, root) != root for p, _ in entries)}
    module_findings = [f for f in findings if f.split(":", 1)[0] in in_module]
    findings = [f for f in findings if f.split(":", 1)[0] not in in_module]
    for name in sorted(in_module & set(names)):
        print("%s: registered in module %s, its findings reported only" % (name, bases[handlers[name][0][0]].name))
    for finding in module_findings:
        print("reported only: " + finding)
    for finding in findings:
        print(finding)
    if findings:
        return 1
    print("%s: the usage of %d engine commands names the options their parsers read" % (program, len(names) - len(in_module & set(names))))
    return 0


sys.exit(main())
