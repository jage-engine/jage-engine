"""Exercise one project's opt-in, markup tools and managed stack without changing the templates."""
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from test_temp import temp_dir  # noqa: E402

cli = Path(sys.argv[1]).resolve()


def run(*args, fails=False):
    p = subprocess.run([cli, *args], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       env=dict(os.environ, JAGE_BATCH="1"))
    if (p.returncode != 0) != fails:
        raise RuntimeError(f"{args} returned {p.returncode}\n{p.stdout}")
    return p.stdout


with temp_dir("jage-menu") as tmp:
    project = tmp / "Harbour"
    run("new", "Harbour", "--folder", project, "--template", "game")
    settings = project / "project.json"
    config = json.loads(settings.read_text(encoding="utf-8"))
    assert not config["settings"].get("framework")
    root = project / "assets/ui/menus"
    root.mkdir(parents=True, exist_ok=True)
    file = root / "menus.json"
    main = dict(id="main", markup="ui/menus/main.xml", default_focus="play", back="ignore")
    manifest = dict(format="jage-menus", version=1, screens=[main])
    file.write_text(json.dumps(manifest), encoding="utf-8")
    xml = root / "main.xml"
    xml.write_text('<UI><Button name="other" loc="missing.term"/></UI>', encoding="utf-8")
    issues = run("menu", "validate", "--project", project, fails=True)
    assert "play" in issues and "missing.term" in issues, issues
    overlap = '<Button name="{}" style="position: absolute; left: 0px; top: 0px; width: 90px; height: 36px;"/>'
    xml.write_text("<UI>" + overlap.format("play") + overlap.format("stranded") + "</UI>", encoding="utf-8")
    assert "stranded" in run("menu", "validate", "--project", project, fails=True)
    xml.write_text('<UI><Button name="play" text="Play"/></UI>', encoding="utf-8")
    assert "main" in run("menu", "list", "--project", project)
    assert "1 screens valid" in run("menu", "validate", "--project", project)
    assert "play" in run("menu", "dump", "main", "--project", project, "--size", "800x450",
                         "--profile", "desktop", "--locale", "en")
    run("menu", "dump", "unknown", "--project", project, fails=True)
    manifest["boot"] = [{"kind": "studio", "image": "missing.png", "alt": "Studio"}]
    file.write_text(json.dumps(manifest), encoding="utf-8")
    assert "missing.png" in run("menu", "validate", "--project", project, fails=True)
    del manifest["boot"]
    file.write_text(json.dumps(manifest), encoding="utf-8")
    source = project / "source"
    for path in source.glob("*.cs"):
        path.unlink()
    for path in (project / "tests").glob("*.cs"):
        path.unlink()
    (source / "Screens.cs").write_text(Path(__file__).with_name("Screens.cs").read_text(encoding="utf-8"), encoding="utf-8")
    counter = Path(__file__).resolve().parents[3] / "csharp/Jage.Runtime/ThreadAllocations.cs"
    (source / counter.name).write_bytes(counter.read_bytes())
    (project / "tests/Menus.cs").write_text("""
using Jage.Testing;
[assembly: PlayMode]
public class MenuTests
{
    [Test]
    public void Stack() { Expect.Equal("ok", Harbour.Game.Result); }
}
""", encoding="utf-8")
    assert "Framework" in run("script", "build", project, fails=True)
    config["settings"]["framework"] = True
    settings.write_text(json.dumps(config), encoding="utf-8")
    result = run("script", "test", "--project", project)
    assert "tests: 1 passed, 0 failed" in result, result
    config["settings"]["framework"] = False
    settings.write_text(json.dumps(config), encoding="utf-8")
    assert "Framework" in run("script", "build", project, fails=True)
    # a page of the game over the framework: neither the Start nor the Escape it is up for opens the pause menu, the next Escape does
    quay = tmp / "Quay"
    run("new", "Quay", "--folder", quay, "--framework")
    run("script", "build", quay)
    keys = [dict(frame=5, key="Enter"), dict(frame=10, menu=str(tmp / "play.json")), dict(frame=12, key="F1"), dict(frame=16, ui=str(tmp / "page.txt")),
            dict(frame=18, gamepad=dict(id=0, buttons=["Start"], frames=2)), dict(frame=24, menu=str(tmp / "start.json")), dict(frame=26, key="Escape"),
            dict(frame=32, menu=str(tmp / "escape.json")), dict(frame=32, ui=str(tmp / "closed.txt")), dict(frame=36, key="Escape"), dict(frame=42, menu=str(tmp / "pause.json"))]
    (tmp / "keys.json").write_text(json.dumps(keys), encoding="utf-8")
    run("play", quay, "--headless", "--frames", "45", "--fixed-hz", "60", "--size", "960x600", "--input", tmp / "keys.json")
    screens = {name: [s["id"] for s in json.loads((tmp / f"{name}.json").read_text(encoding="utf-8"))] for name in ("play", "start", "escape", "pause")}
    assert screens == dict(play=[], start=[], escape=[], pause=["pause"]), screens
    assert "credits-page" in (tmp / "page.txt").read_text(encoding="utf-8")
    assert "credits-page" not in (tmp / "closed.txt").read_text(encoding="utf-8")
