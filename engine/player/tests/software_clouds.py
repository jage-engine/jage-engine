"""Where the device draws in software a start marches no clouds at any quality tier, and a run that picks its tier by itself begins at low; every other device
draws as its tier says (manual 26, "Quality where the device draws in software").
usage: software_clouds.py <jage> <project with a scene Empty>"""
import json
import os
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from graphics_device import no_device, skip_without_device  # noqa: E402
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402

cli, fixture = Path(sys.argv[1]).resolve(), Path(sys.argv[2])
HANG_S = 600  # a hang guard, not a measure
MARCH = ["weather-clouds-march", "weather-clouds-sky-deck"]  # the two pipelines that draw the clouds' volume
LAYER = "weather-layer-shadow-map"  # the layer's own

with temp_dir("player-software-clouds") as folder:
    root = Path(folder).resolve()
    home = root / "profile"
    home.mkdir()
    env = dict(os.environ, HOME=str(home), JAGE_USER_CACHE_DIR=str(home / "cache"), JAGE_USER_DATA_DIR=str(home / "data"), JAGE_SHADER_CACHE=str(home / "shaders"),
               XDG_DATA_HOME=str(home), LOCALAPPDATA=str(home), APPDATA=str(home), JAGE_CACHE_SERVER="off")
    project = root / "Project"
    copy_project(fixture, project)
    settings = project / "project.json"
    doc = json.loads(settings.read_text(encoding="utf-8"))
    doc["documents"] = [dict(d, boot=True) for d in doc["documents"] if d["name"] == "Empty"]
    doc["settings"]["player"]["product_name"] = "Software Clouds"

    def write_project(framework):
        doc["settings"]["framework"] = framework
        settings.write_text(json.dumps(doc), encoding="utf-8")

    write_project(False)
    scene = project / "scenes/Empty"

    def write_object(tag, name, components):
        at = {"position": [0.0, 0.0, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]}
        described = {"id": tag, "stable": "5f1a2e0000" + tag, "name": name, "components": dict(components, Transform=at), "children": []}
        (scene / "objects" / f"{tag}.json").write_text(json.dumps(described), encoding="utf-8")

    def write_weather(**more):
        write_object("aaaaad", "Weather", {"Weather": dict({"preset": "Overcast"}, **more)})

    write_object("aaaaac", "Sky", {"Sky": {"time_of_day": 11.0}})
    write_weather()
    listing = json.loads((scene / "scene.json").read_text(encoding="utf-8"))
    listing.update(objects=listing["objects"] + ["aaaaac", "aaaaad"], next_id=5)
    (scene / "scene.json").write_text(json.dumps(listing), encoding="utf-8")

    def run(*args, **more):
        p = subprocess.run([cli, *args], cwd=root, env=dict(env, **more), text=True, capture_output=True, encoding="utf-8", errors="replace", timeout=HANG_S)
        said = p.stdout + p.stderr
        if p.returncode != 0 and no_device(said):
            skip_without_device("a start with clouds on a software device", said)
        assert p.returncode == 0, ([str(a) for a in args], p.returncode, said[-4000:])
        return p.stdout

    def play(name, *more):
        """The report of a run of three frames and the steps it took: its programs and its pipelines by name."""
        steps = root / f"{name}.steps"
        steps.write_text("", encoding="utf-8")
        said = run("play", project, "--offscreen", "--no-splash", "--size", "160x90", "--fixed-hz", "60", "--frames", "3", "--audio-device", "none", *more, JAGE_PROGRESS_FILE=str(steps))
        return said, [line.split("\t", 1)[1] for line in steps.read_text(encoding="utf-8", errors="replace").splitlines() if "\t" in line]

    def start(name, tier, marched, *more):
        said, steps = play(name, "--json", *more)
        report = json.loads(said)
        made = [m for m in MARCH if any(s.endswith(" " + m) for s in steps)]
        layer = any(s.endswith(" " + LAYER) for s in steps)
        print(f"{name}: tier {report['quality_tier']}, {report['frames']} frames, {'the march' if made else 'no march'}, {'the layer' if layer else 'no layer'}", flush=True)
        assert report["quality_tier"] == tier and report["frames"] == 3, (name, tier, report["quality_tier"], report["frames"])
        assert made == (MARCH if marched else []), (name, "the clouds' march", made, "expected", marched)
        assert marched or layer, (name, "draws neither form of the clouds")
        return steps

    run("assets", "scan", "--project", project)
    device = json.loads(run("rhi-info", "--json"))
    software = device["software"]
    print(f"{device['device']}, {device['backend']}{', draws in software' if software else ''}", flush=True)

    marches = not (software and device["backend"] == "d3d12")  # on Direct3D 12's software device a start that marches can stand
    if software and marches:
        # a build's census of one tier makes every program of the clouds and the sky that a start at this tier asks for on a software device
        play("census", "--shader-census", "--list-only", "--tier", "high", "--shader-requests", root / "requests.txt", "--pipeline-list", root / "pipelines.bin")
    steps = start("high", "high", not software, "--tier", "high")
    missing = [s for s in steps if s.startswith("compile ") and any(part in s.lower() for part in ("cloud", "sky", "weather"))]
    assert not (software and marches) or not missing, ("the census of its tier left these to the start", missing)
    start("medium", "medium", not software, "--tier", "medium")
    # nobody named a tier: a run that picks its own begins at low in software, one that nobody watches keeps the project's
    start("picks", "low" if software else "high", not software, "--auto-tier")
    start("unwatched", "high", not software)

    # the player's own pick stands, in the file too, also where the scene itself asks for the march
    write_project(True)  # the command answers for a game with the framework's settings alone
    run("settings", "set", "graphics.tier", "high", "--project", project)
    write_project(False)
    saved = next(home.rglob("graphics.json"))
    before = saved.read_bytes()
    write_weather(cloud_tier="Volumetric")
    start("picked", "high", not software, "--auto-tier")
    assert saved.read_bytes() == before and json.loads(before)["tier"] == "high", saved.read_text(encoding="utf-8")

    # asked for by name on the start line
    if marches:
        start("named", "high", True, "--tier", "high", "--set", "weather.clouds=volumetric")
print("ok")
