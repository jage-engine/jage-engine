"""A menu's run without a screen reader: nothing is read aloud, and no warning stands in the way of --fail-on warning.
A boot step that cannot be read is one warning, and the others run. A project's page in place of the framework's is one line of the log."""
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from test_temp import temp_dir  # noqa: E402

cli = Path(sys.argv[1]).resolve()
# a system voice whose events nobody takes is named 5 s after the first word, on Apple's systems alone
SECONDS = 7 if sys.platform == "darwin" else 1
FRAME_TEST = """
using System.Collections;
using System.Diagnostics;
using System.Threading;
using Jage.Framework;
using Jage.Testing;
[assembly: PlayMode]
public class QuietTests
{
    [FrameTest]
    public IEnumerator ABootStepRunsWithoutAReader()
    {
        Expect.True(Menus.RunBoot([new("legal") { Text = "A notice" }]));
        yield return null;
        Expect.True(Menus.IsOpen);
        for (var clock = Stopwatch.StartNew(); clock.Elapsed.TotalSeconds < SECONDS;)
        {
            Thread.Sleep(20);
            yield return null;
        }
    }

    [FrameTest]
    public IEnumerator AStepThatCannotBeReadIsLeftOutAlone()
    {
        Menus.Clear();
        yield return null;
        Expect.True(Menus.RunBoot([new("previuos"), new("studio"), new("photosensitivity") { Minimum = 0, Fade = 0 },
            new("photosensitivity"), new("notice") { Text = "A notice", Duration = float.NaN }, new("autosave") { Minimum = 0, Fade = 0 }]));
        yield return null;
        foreach (string step in new[] { "photosensitivity", "autosave" })
        {
            Expect.Equal("jage.boot." + step, Menus.Top);
            Menus.Back();
            for (int i = 0; i < 10 && Menus.Top == "jage.boot." + step; ++i) yield return null;
        }
        Expect.False((Menus.Top ?? "").StartsWith("jage.boot"));
    }
}
""".replace("SECONDS", str(SECONDS))

with temp_dir("jage-quiet-menu") as home:
    env = dict(os.environ, HOME=str(home), JAGE_USER_CACHE_DIR=str(home / "cache"), JAGE_USER_DATA_DIR=str(home / "data"),
               XDG_DATA_HOME=str(home), APPDATA=str(home), JAGE_BATCH="1")

    def run(*args):
        p = subprocess.run([cli, *args], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace")
        assert p.returncode == 0, f"{[str(a) for a in args]} ended with {p.returncode}\n{p.stdout[-6000:]}"
        return p.stdout

    project = home / "Harbour"
    run("new", "Harbour", "--folder", project, "--framework")
    for path in (project / "tests").glob("*.cs"):
        path.unlink()
    (project / "tests").mkdir(exist_ok=True)
    (project / "tests/Quiet.cs").write_text(FRAME_TEST, encoding="utf-8")
    output = run("script", "test", "--project", project)
    assert "tests: 2 passed, 0 failed" in output and "speech" not in output, output
    left_out = [line for line in output.splitlines() if "leaves out the boot step at index" in line]
    named = ['index 0, kind "previuos"', 'index 1, kind "studio"', 'index 3, kind "photosensitivity"', 'index 4, kind "notice"']
    assert len(left_out) == len(named) and all(name in line for name, line in zip(named, left_out)), output

    manifest = project / "assets/ui/menus/menus.json"
    data = json.loads(manifest.read_text(encoding="utf-8"))
    data["boot"] = [dict(kind="notice", text="A notice", duration=0.01, fade=0)]
    manifest.write_text(json.dumps(data), encoding="utf-8")
    menu, script = home / "menu.json", home / "input.json"
    script.write_text(json.dumps([dict(frame=59, menu=str(menu))]), encoding="utf-8")

    def play():
        output = run("play", project, "--headless", "--fixed-hz", "60", "--frames", "60", "--input", script, "--fail-on", "warning", "--log-level", "info")
        assert [s["id"] for s in json.loads(menu.read_text(encoding="utf-8"))] == ["main"]
        return [line for line in output.splitlines() if "replaces the framework's page" in line]

    assert play() == []
    names = dict(logo="Image", icon="VisualElement", title="Label", body="Label", languages="ScrollView")
    rows = "".join(f'<{kind} name="{name}"/>' for name, kind in names.items())
    data["boot"].append(dict(kind="notice", id="second", text="Another notice", duration=0.01, fade=0))
    manifest.write_text(json.dumps(data), encoding="utf-8")
    (project / "assets/ui/menus/boot.xml").write_text(f'<UI><VisualElement name="stage">{rows}<Button name="continue"/></VisualElement></UI>', encoding="utf-8")
    run("assets", "scan", "--project", project)
    told = play()
    assert len(told) == 1 and "ui/menus/boot.xml" in told[0], told
