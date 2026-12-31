"""A desktop player's first launch, unclean restart and clean restart under one isolated profile."""
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from test_temp import temp_dir  # noqa: E402

cli = Path(sys.argv[1]).resolve()

with temp_dir("jage-boot") as home:
    env = dict(os.environ, HOME=str(home), JAGE_USER_CACHE_DIR=str(home / "cache"),
               JAGE_USER_DATA_DIR=str(home / "data"), XDG_DATA_HOME=str(home), APPDATA=str(home), JAGE_BATCH="1")
    project = home / "Harbour"

    def run(*args):
        p = subprocess.run([cli, *args], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        assert p.returncode == 0, p.stdout

    run("new", "Harbour", "--folder", project, "--template", "game")
    settings = project / "project.json"
    config = json.loads(settings.read_text(encoding="utf-8"))
    config["settings"]["framework"] = True
    config["settings"]["player"]["product_name"] = home.name
    settings.write_text(json.dumps(config), encoding="utf-8")
    for path in (project / "source").glob("*.cs"):
        path.unlink()
    menus = project / "assets/ui/menus"
    menus.mkdir(parents=True, exist_ok=True)
    step = dict(kind="notice", text="First launch", first=True, duration=0.01, fade=0)
    manifest = dict(format="jage-menus", version=1, screens=[], boot=[step])
    (menus / "menus.json").write_text(json.dumps(manifest), encoding="utf-8")
    run("assets", "scan", "--project", project)
    play = ("play", project, "--headless", "--frames", "6", "--fixed-hz", "60", "--fail-on", "error")
    run(*play)
    log, = home.rglob("player.log")
    crashes = log.with_name("crashes")
    assert not crashes.exists()  # no run in front of a person, no crash
    # what a windowed run leaves that was stopped from outside
    marker = crashes / "game-77-1700000000000.running"
    crashes.mkdir()
    log.write_text("outside tail\n" + "line\n" * 29 + "last frame sentinel\n", encoding="utf-8")
    marker.write_text("jage-run 1\nrole game\n", encoding="utf-8")
    run(*play)
    current = log.read_text(encoding="utf-8")
    assert "last frame sentinel" in current and "outside tail" not in current, current[-1200:]
    report, = crashes.iterdir()
    assert report.name.endswith("Z-game-77.new.txt") and "\nreason unknown\n" in report.read_text(encoding="utf-8"), report
    assert f"closed unexpectedly last time. Record: {crashes.as_posix()}" in current.replace("\\", "/"), current[-1200:]
    prefs = log.with_name("preferences.json")
    assert "jage.boot/notice" in prefs.read_text(encoding="utf-8")
    run(*play)
    # the run before this one ended in order; the report waits for a window that shows it
    current = log.read_text(encoding="utf-8")
    assert "last frame sentinel" not in current and "closed unexpectedly last time" in current and list(crashes.iterdir()) == [report]
    # player.crash_records off: nothing is looked for, held or told
    config["settings"]["player"]["crash_records"] = False
    settings.write_text(json.dumps(config), encoding="utf-8")
    marker.write_text("jage-run 1\nrole game\n", encoding="utf-8")
    run(*play)
    assert "closed unexpectedly" not in log.read_text(encoding="utf-8") and marker.exists()
