"""The Relay cutscene in the renderer and both built test games."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools" / "ci"))
from graphics_device import no_device, skip_without_device  # noqa: E402
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402


def run(argv, home, mark):
    home.mkdir(exist_ok=True)
    env = dict(os.environ, HOME=str(home), APPDATA=str(home), XDG_DATA_HOME=str(home), XDG_CONFIG_HOME=str(home),
               JAGE_BATCH="1", JAGE_USER_CACHE_DIR=str(home), JAGE_TESTGAME_HOOK="sequence", JAGE_RELAY_MARK=mark)
    env.pop("JAGE_USER_DATA_DIR", None)  # HOME names the user data here
    env.setdefault("MESA_SHADER_CACHE_DIR", str(home.parent / "shaders"))
    result = subprocess.run(argv, env=env, cwd=home, capture_output=True, timeout=360, text=True, errors="replace")
    text = result.stdout + result.stderr
    if result.returncode and (no_device(text) or "native graphics backend" in text):
        skip_without_device("player.sequence", text)
    logs = "".join(log.read_text(encoding="utf-8", errors="replace") for log in home.rglob("*player.log"))
    assert result.returncode == 0, (argv, result.returncode, text[-1500:], logs[-1500:])
    return logs or text


cli, project, layout, exe, module = map(Path, sys.argv[1:])
with temp_dir("jage-relay") as tmp:
    root = Path(tmp)
    player = root / "player"
    copy_project(layout, player, layout=True)
    shutil.rmtree(player / "content", ignore_errors=True)
    shutil.copy2(module, player / module.name)
    source = player / "content"
    copy_project(project, source)
    run([cli, "sequence", "render", source, "--sequence", "relay.sequence.json", "--scene", "main",
         "--director", "aaaaak", "--at", "1,2.25,3.5", "--size", "480x270", "--out", "stills"], root / "render", "")
    config = player / "player.json"
    managed = json.loads(config.read_text(encoding="utf-8"))
    native = {"project": "content", "modules": [module.name]}
    for game, settings in (("cpp", native), ("cs", managed)):
        config.write_text(json.dumps(settings), encoding="utf-8")
        for index, mark in enumerate(("1000000000", "2250000000", "3500000000", "skip", "play")):
            home = root / f"{game}-{mark}"
            capture = home / "relay.png"
            log = run([player / exe, "--offscreen", "--batch-mode", "--no-splash", "--fixed-hz", "60", "--low-dpi",
                       "--frames", "252" if mark == "play" else "12", "--size", "480x270", "--screenshot", capture], home, mark)
            if mark in ("skip", "play"):
                assert log.count("relay.received 07") == 1, (game, mark, log[-1200:])
                assert log.count("relay finished") == int(mark == "play"), (game, mark, log[-1200:])
                assert log.count("relay skipped") == int(mark == "skip"), (game, mark, log[-1200:])
            else:
                expected = source / "stills" / f"{index}.png"
                assert capture.read_bytes() == expected.read_bytes(), (game, mark, capture, expected, log[-1200:])
            print(game, mark, "passed")
