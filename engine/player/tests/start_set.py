"""The first start of a new game with an empty store: the engine brings every program it asks for, on a Mac as a library too, or its log says what is
missing and what cures it (manual 07, "The shaders an engine brings"). usage: start_set.py <jage> <share/jage>"""
import json
import os
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from graphics_device import no_device, skip_without_device  # noqa: E402
from test_temp import temp_dir  # noqa: E402

cli, share = Path(sys.argv[1]).resolve(), Path(sys.argv[2])
HANG_S = 240  # a hang guard, not a measure
brought = json.loads((share / "compiled-shaders/start.json").read_text(encoding="utf-8"))
print(brought["line"])

for template in ("game", "coop"):
    with temp_dir("player-start-set") as folder:
        root = Path(folder).resolve()
        home = root / "profile"
        home.mkdir()
        steps, report, log = root / "steps.txt", root / "start.json", root / "start.log"
        steps.write_text("", encoding="utf-8")
        env = dict(os.environ, HOME=str(home), JAGE_USER_CACHE_DIR=str(home / "cache"), JAGE_USER_DATA_DIR=str(home / "data"), JAGE_SHADER_CACHE=str(home / "shaders"),
                   XDG_DATA_HOME=str(home), LOCALAPPDATA=str(home), APPDATA=str(home), JAGE_CACHE_SERVER="off", MTL_SHADER_VALIDATION="0")  # under shader validation Metal takes the texts

        def run(*args, **more):
            p = subprocess.run([cli, *args], cwd=root, env=dict(env, **more), text=True, capture_output=True, timeout=HANG_S)
            if p.returncode == 3 and no_device(p.stdout + p.stderr):
                skip_without_device("the first start of a new game", p.stdout + p.stderr)
            assert p.returncode == 0, ([str(a) for a in args], p.returncode, (p.stdout + p.stderr)[-4000:])

        project = root / "Harbour"
        run("new", "Harbour", "--template", template, "--folder", project)
        run("script", "build", project)
        run("play", project, "--offscreen", "--splash", "--frames", "3", "--size", "640x360", "--startup-report", report, "--log", log, JAGE_PROGRESS_FILE=str(steps))
        asked = [line.split("\tcompile ")[1] for line in steps.read_text(encoding="utf-8", errors="replace").splitlines() if "\tcompile " in line]
        said = [line for line in log.read_text(encoding="utf-8").splitlines() if "compiled on this machine: " in line or "compiled from Metal text by this system: " in line]
        data = json.loads(report.read_text(encoding="utf-8"))
        shaders = data["shaders"]
        metal = data["backend"] == "metal"
        print(f"{template}: {len(asked)} programs compiled" + (f", {shaders['from_source']} shaders from Metal text, {shaders['from_library']} from a library" if metal else ""))
        for line in said:
            print("   ", line)
        if brought["programs"] == 0:  # an engine built without the step says so
            assert asked and any(brought["line"] in line for line in said), (len(asked), said)
            continue
        assert not asked, (template, "the engine does not bring", asked)
        if not metal:
            continue
        if brought["libraries"] == brought["programs"]:
            assert shaders["from_source"] == 0 and shaders["from_library"] > 0 and not said, (template, shaders, said)
        else:
            assert any(brought["line"] in line and brought["cure"] in line for line in said), (template, shaders, said)
