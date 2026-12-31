"""A fault in a menu's files: a sheet's costs itself alone, a first screen that cannot open ends the run with an exit code and the file's name."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from test_temp import temp_dir  # noqa: E402

cli = Path(sys.argv[1]).resolve()
CONTENT = 30  # the exit code of damaged content (manual 26)

FAULTS = [".starter { text-glow: 3px; }", ".starter { padding-left: wide; }", ".starter:glowing { width: 1px; }",
          '@import "more.uss";', "@supports (glow: 1) { .starter { width: 1px; } }", "Button { padding-top: var(--wide); }"]
NAMED = ["unknown declaration text-glow: 3px", "unknown declaration padding-left: wide", "unknown pseudo-class :glowing",
         '@import "more.uss"', "@supports (glow: 1)", "invalid var() declaration value: far"]
FRAME_TEST = """
using System.Collections;
using Jage.Framework;
using Jage.Testing;
[assembly: PlayMode]
public class MenuTests
{
    [FrameTest]
    public IEnumerator TheMenuOpens()
    {
        Menus.Push<Harbour.MainMenu>();
        yield return null;
        Expect.True(Menus.IsOpen);
    }
}
"""

with temp_dir("jage-menu-faults") as home:
    env = dict(os.environ, HOME=str(home), JAGE_USER_CACHE_DIR=str(home / "cache"), JAGE_USER_DATA_DIR=str(home / "data"),
               XDG_DATA_HOME=str(home), APPDATA=str(home), JAGE_BATCH="1")

    def run(*args, code=0):
        p = subprocess.run([cli, *args], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace")
        assert p.returncode == code, f"{[str(a) for a in args]} ended with {p.returncode}, not {code}\n{p.stdout[-6000:]}"
        return p.stdout

    project = home / "Harbour"
    run("new", "Harbour", "--folder", project, "--framework")
    for path in (project / "tests").glob("*.cs"):
        path.unlink()
    (project / "tests").mkdir(exist_ok=True)
    (project / "tests/Menus.cs").write_text(FRAME_TEST, encoding="utf-8")
    menus = project / "assets/ui/menus"
    main, manifest, theme = menus / "main.xml", menus / "menus.json", project / "assets/ui/themes/base.uss"
    whole = {path: path.read_text(encoding="utf-8") for path in (main, manifest, theme)}
    faulty = whole[theme].rstrip("\n") + "\n:root { --wide: far; }\n"
    first = faulty.count("\n") + 1
    # a good rule after every fault shows that the rest of the sheet applies
    faulty += "\n".join(FAULTS) + "\n#play { margin-left: 31px; }\n"
    cut = whole[main].replace("</UI>", "")

    theme.write_text(faulty, encoding="utf-8")
    assert "tests: 1 passed, 0 failed" in run("script", "test", "--project", project)
    theme.write_text(whole[theme], encoding="utf-8")
    main.write_text(cut, encoding="utf-8")
    failed = run("script", "test", "--project", project, code=1)
    assert "ui/menus/main.xml: line" in failed, failed
    main.write_text(whole[main], encoding="utf-8")

    # the player without the game's code: the boot's page and the start screen both take the theme
    source = {path: path.read_text(encoding="utf-8") for path in (project / "source").glob("*.cs")}
    for path in [*source, project / "tests/Menus.cs"]:
        path.unlink()
    data = json.loads(whole[manifest])
    data["boot"] = [dict(kind="notice", text="A notice", duration=0.01, fade=0)]
    manifest.write_text(json.dumps(data), encoding="utf-8")
    script = home / "input.json"

    def play(*more, code=0):
        rows = [dict(frame=10, menu=str(home / "menu.json")), dict(frame=10, ui=str(home / "ui.txt"))]
        script.write_text(json.dumps(rows), encoding="utf-8")
        for name in ("menu.json", "ui.txt"):
            (home / name).unlink(missing_ok=True)
        return run("play", project, "--headless", "--fixed-hz", "60", "--size", "1120x672", "--input", script, *(more or ("--frames", "14")), code=code)

    def told(text):
        # a run lists its warnings and errors once more at its end
        return [r for r in output.splitlines() if text in r and not r.startswith("  issue: ")]

    def opened():
        return [s["id"] for s in json.loads((home / "menu.json").read_text(encoding="utf-8"))]

    play()
    assert opened() == ["main"], opened()
    assert "mar 0/0/0/31" not in (home / "ui.txt").read_text(encoding="utf-8")

    theme.write_text(faulty, encoding="utf-8")
    output = play()
    assert opened() == ["main"], output
    assert "#play" in (home / "ui.txt").read_text(encoding="utf-8")
    row, = [r for r in (home / "ui.txt").read_text(encoding="utf-8").splitlines() if "#play" in r]
    assert row.split(" mar ")[1].split(" ")[0].endswith("/31"), row
    for i, text in enumerate(NAMED):
        lines = told(text)
        assert len(lines) == 1 and f"ui/themes/base.uss:{first + i}: " in lines[0], (text, output)
    # the validators still refuse, and name every place once
    refused = run("menu", "validate", "--project", project, "--locale", "en", code=1)
    for i, text in enumerate(NAMED):
        lines = [r for r in refused.splitlines() if r.startswith(f"ui/themes/base.uss:{first + i}: ") and text in r]
        assert len(lines) == 1, (text, refused)
    refused = run("ui", "validate", main, "--style", theme, code=1)
    assert all(text in refused for text in NAMED), refused
    theme.write_text(whole[theme], encoding="utf-8")

    data["screens"][0]["styles"].append("ui/menus/absent.uss")
    manifest.write_text(json.dumps(data), encoding="utf-8")
    output = play()
    assert opened() == ["main"] and len(told("ui/menus/absent.uss")) == 1, output
    data["screens"][0]["styles"].pop()
    manifest.write_text(json.dumps(data), encoding="utf-8")

    # no first screen, no game: also in the run's last frame
    main.write_text(cut, encoding="utf-8")
    for frames in ("40", "2"):
        output = play("--frames", frames, code=CONTENT)
        assert "ui/menus/main.xml: line" in output, output
    main.write_text(whole[main], encoding="utf-8")
    boot = menus / "boot.xml"
    boot.write_text("<UI><Label name=\"title\"/></UI>", encoding="utf-8")
    run("assets", "scan", "--project", project)
    output = play(code=CONTENT)
    assert "ui/menus/boot.xml has no element named stage" in output, output
    boot.unlink()
    run("assets", "scan", "--project", project)

    # a menus.json that does not read says where, and ends the run only when nothing else opens a first screen
    lines = whole[manifest].splitlines(keepends=True)
    broken = "".join([*lines[:5], "  oops\n", *lines[5:]])
    where = "ui/menus/menus.json: line 6: "
    manifest.write_text(broken, encoding="utf-8")
    output = play(code=CONTENT)
    assert where in output, output
    manifest.write_text("", encoding="utf-8")
    output = play(code=CONTENT)
    assert "ui/menus/menus.json: the file is empty" in output, output
    manifest.write_text(broken.replace('  "start": "main",\n', "\n"), encoding="utf-8")
    output = play()
    assert opened() == [] and len(told(where)) == 1, output
    manifest.write_text(broken, encoding="utf-8")
    for path, text in source.items():
        path.write_text(text, encoding="utf-8")
    game = project / "source/Game.cs"
    named, setups = re.subn(r"(Setup\(GameSetup game\)\s*\{)", r"\1 game.Menus.Start<MainMenu>();", source[game])
    assert setups == 1, named
    named = "using Jage.Framework;\nusing Screen = Jage.Screen;\n" + named
    game.write_text(named, encoding="utf-8")
    output = play()
    assert opened() == ["main"] and len(told(where)) == 1, output
