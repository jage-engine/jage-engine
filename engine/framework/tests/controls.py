"""Drive the built-in controls page and start a fresh host with its overrides."""
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from test_temp import temp_dir  # noqa: E402

cli = Path(sys.argv[1]).resolve()


def run(*args):
    # the player's settings of a run stay in the folder of the test
    env = dict(os.environ, HOME=str(tmp), JAGE_USER_CACHE_DIR=str(tmp / "cache"), JAGE_USER_DATA_DIR=str(tmp / "data"),
               XDG_DATA_HOME=str(tmp), APPDATA=str(tmp), JAGE_BATCH="1")
    p = subprocess.run([cli, *args], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    if p.returncode:
        raise RuntimeError(p.stdout)
    return p.stdout


with temp_dir("jage-controls") as tmp:
    save = tmp / "player" / "controls.json"
    project = tmp / "Harbour"
    run("new", "Harbour", "--folder", project, "--template", "game")
    settings = project / "project.json"
    config = json.loads(settings.read_text(encoding="utf-8"))
    config["settings"]["framework"] = True
    config["settings"]["player"]["product_name"] = tmp.name
    settings.write_text(json.dumps(config), encoding="utf-8")
    for folder in ["source", "tests"]:
        for path in (project / folder).glob("*.cs"):
            path.unlink()
    src = Path(__file__).with_name("Controls.cs")
    (project / "source/Game.cs").write_text(src.read_text(encoding="utf-8"), encoding="utf-8")
    for restart in [False, True]:
        trace = Path(str(save) + ".result")
        trace.parent.mkdir(exist_ok=True)
        trace.unlink(missing_ok=True)
        script = tmp / "input.json"
        keys = [] if restart else [(3, "F"), (5, "Escape"), (9, "A"), (13, "F")]
        events = [{"frame": n, "key": k} for n, k in keys]
        if not restart:
            events.append({"frame": 17, "gamepad": {"id": 0, "frames": 1, "buttons": ["West"]}})
        script.write_text(json.dumps(events), encoding="utf-8")
        result = run("play", project, "--headless", "--frames", "22", "--fixed-hz", "60",
                     "--input", script, "--size", "960x600", "--json", "--", "--bindings", save)
        assert trace.exists(), result
        assert trace.read_text() == "ok", trace.read_text()
        data = json.loads(save.read_text(encoding="utf-8"))
        assert data["format"] == "jage-input-overrides"
        if restart:
            assert data["maps"] == [], data
        else:
            action = data["maps"][0]["actions"][0]
            assert action["name"] == "Jump", data
            assert [b["now"]["path"] for b in action["bindings"]] == ["<Keyboard>/f", "<Gamepad>/buttonWest"], data
    # a row that only the settings file declares, and a file of overrides with a map this game does not make
    table = project / "assets/settings/settings.json"
    table.parent.mkdir(exist_ok=True)
    assert not table.exists()
    table.write_text(json.dumps({"format": "jage-settings", "version": 1, "settings": [
        {"key": "controls.roll", "type": "binding", "group": "controls", "default": "<Keyboard>/r",
         "map": "Play", "action": "Roll", "slot": 0, "device": "Keyboard"}]}), encoding="utf-8")
    run("assets", "scan", "--project", project)
    rows = tmp / "rows.txt"
    kept = Path(str(rows) + ".controls.json")
    vehicle = {"name": "Vehicle", "actions": [{"name": "Horn", "bindings": [
        {"index": 0, "was": {"path": "<Keyboard>/e"}, "now": {"path": "<Keyboard>/v"}}]}]}
    kept.write_text(json.dumps({"format": "jage-input-overrides", "version": 1, "maps": [vehicle]}), encoding="utf-8")
    result = run("play", project, "--headless", "--frames", "250", "--fixed-hz", "60", "--size", "960x600", "--json", "--", "--rows", rows)
    assert rows.exists(), result
    assert rows.read_text(encoding="utf-8") == "ok", rows.read_text(encoding="utf-8") + "\n" + result
    # the file follows every row, not the last conflict alone, and keeps the map it does not know
    data = json.loads(kept.read_text(encoding="utf-8"))
    play, other = data["maps"]
    now = {a["name"]: a["bindings"][0]["now"]["path"] for a in play["actions"]}
    want = {"Jump": "u", "Dash": "j", "Crouch": "k", "Fire": "z", "Use": "", "Roll": "m"}
    assert now == {name: key and "<Keyboard>/" + key for name, key in want.items()}, now
    assert other == vehicle, other
    # a new start: the rows' controls stand against an older one in the file
    next(a for a in play["actions"] if a["name"] == "Jump")["bindings"][0]["now"]["path"] = "<Keyboard>/y"
    kept.write_text(json.dumps(data), encoding="utf-8")
    again = tmp / "again.txt"
    kept.rename(str(again) + ".controls.json")
    result = run("play", project, "--headless", "--frames", "10", "--fixed-hz", "60", "--size", "960x600", "--json", "--", "--rows-again", again)
    assert again.exists(), result
    late, loaded = again.read_text(encoding="utf-8").splitlines()
    have = "Jump <Keyboard>/u, Dash <Keyboard>/j, Crouch <Keyboard>/k, Fire <Keyboard>/z, Use {}, Roll <Keyboard>/m"
    assert late == have.format("<Keyboard>/u"), "next start: " + late
    assert loaded == have.format(""), "next start with the file: " + loaded
    mouse = tmp / "mouse.txt"
    script = tmp / "escape.json"
    script.write_text(json.dumps([{"frame": 5, "key": "Escape"}]), encoding="utf-8")
    result = run("play", project, "--headless", "--frames", "10", "--fixed-hz", "60", "--input", script, "--size", "960x600", "--json", "--", "--mouse", mouse)
    assert mouse.exists(), result
    assert mouse.read_text(encoding="utf-8") == "ok", mouse.read_text(encoding="utf-8")
