"""World.Default in a played game: the game's own world, the one its systems get, with its simulation (manual 22, "The default world")."""
import json
import os
import pathlib
import subprocess
import sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

cli, project, assembly = sys.argv[1:]
with temp_dir("world-default") as folder:
    root = pathlib.Path(folder)
    answers, dump, script = root / "default.txt", root / "dump.jsonl", root / "script.json"
    # the dump at frame 4 reads the world as frame 3 left it, the frame whose Presentation wrote the answers
    script.write_text(json.dumps([{"frame": 4, "dump": dump.as_posix()}]), encoding="utf-8")
    env = dict(os.environ, JAGE_TESTGAME_HOOK="world-default")
    result = subprocess.run([cli, "play", project, "--assembly", assembly, "--headless", "--fixed-hz", "60", "--frames", "10", "--input", str(script), "--json",
                             "--", "--world-default", str(answers)], env=env, capture_output=True, text=True, timeout=90)
    assert result.returncode == 7, (result.returncode, result.stdout[-2000:], result.stderr[-2000:])
    values = dict(line.split(" ", 1) for line in answers.read_text(encoding="utf-8").splitlines())
    entities = sum(1 for line in dump.read_text(encoding="utf-8").splitlines() if "entity" in json.loads(line))
    assert values == {"count": str(entities), "same": "true", "simulation": "true"}, (values, entities)
    print(f"World.Default in jage play: {entities} entities, the systems' world, its simulation bound")
