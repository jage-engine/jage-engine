"""Run an opt-in game twice against an isolated player profile and check the catalog tools."""
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from test_temp import temp_dir  # noqa: E402

cli = Path(sys.argv[1]).resolve()


def run(*args, fails=False):
    p = subprocess.run([cli, *args], env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if (p.returncode != 0) != fails:
        raise RuntimeError(f"{args} returned {p.returncode}\n{p.stdout}")
    return p.stdout


with temp_dir("jage-achievements") as home:
    env = dict(os.environ, HOME=str(home), JAGE_USER_CACHE_DIR=str(home / "cache"),
               JAGE_USER_DATA_DIR=str(home / "data"), USERPROFILE=str(home), APPDATA=str(home),
               LOCALAPPDATA=str(home), XDG_DATA_HOME=str(home), JAGE_BATCH="1")
    project = home / "Harbour"
    run("new", "Harbour", "--folder", project, "--template", "game")
    settings = project / "project.json"
    config = json.loads(settings.read_text(encoding="utf-8"))
    config["settings"]["framework"] = True
    settings.write_text(json.dumps(config), encoding="utf-8")
    catalog = project / "assets/achievements.json"
    catalog.write_text(json.dumps({
        "stats": [{"id": "fish", "type": "int", "steam": "FISH"}, {"id": "speed", "type": "float"}],
        "achievements": [{"id": "cast", "steam": "CAST"},
                         {"id": "ports", "target": 3, "notifySteps": 3, "googlePlay": "g", "gameCenter": "c", "title": "awards.ports"}]
    }), encoding="utf-8")
    for folder in ("source", "tests"):
        for path in (project / folder).glob("*.cs"):
            path.unlink()
    source = Path(__file__).with_name("AchievementGame.cs").read_text(encoding="utf-8")
    (project / "source/Game.cs").write_text(source, encoding="utf-8")
    (project / "tests/GameTest.cs").write_text("""
using Jage.Testing;
[assembly: PlayMode]
public class AchievementTests
{
    [Test]
    public void Play() { Expect.Equal("ok", Harbour.Game.Result); }
}
""", encoding="utf-8")
    result = run("script", "test", "--project", project)
    assert "tests: 1 passed, 0 failed" in result, result
    (project / "second-launch").touch()
    result = run("script", "test", "--project", project)
    assert "tests: 1 passed, 0 failed" in result, result
    checked = run("achievements", "validate", "--project", project)
    assert "4 definitions valid" in checked, checked
    assert "cast: no title" in checked and "ports: no title" not in checked and "fish: no title" not in checked, checked
    config["settings"]["achievements"] = {"showUnlocked": False}
    settings.write_text(json.dumps(config), encoding="utf-8")
    (project / "quiet-launch").touch()
    result = run("script", "test", "--project", project)
    assert "tests: 1 passed, 0 failed" in result, result
    assert "ports" in run("achievements", "list", "--project", project)
    catalog.write_text('{"stats":[{"id":"invalid","type":"number"}]}', encoding="utf-8")
    assert "invalid" in run("achievements", "validate", "--project", project, fails=True)
