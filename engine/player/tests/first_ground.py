"""The first step of a streamed world stands on its ground (manual 26, "The ground of the first step"): in jage play and in a built game, by
frame number and on the wall clock, the ground around the start is in before frame 1 and a character on a chunk's floor loses no height; by
frame number all chunks around the start are active and the floor of the next chunk is there in frame 1 as well. A damaged chunk ends a run on the wall clock with exit code
3 and its name, under the start and beside it. The game reads the streamed world's name and folder in its first step, with the ground in, and
hears of it once (manual 41, "The world a game stands in").

first_ground.py <jage>"""
import json
import os
import pathlib
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from graphics_device import no_device, skip_without_device  # noqa: E402
from test_temp import temp_dir  # noqa: E402

FLOOR = 100.5


def run(args, env=None, timeout=600, code=0):
    r = subprocess.run([str(a) for a in args], env=env, capture_output=True, text=True, timeout=timeout, errors="replace")
    if no_device(r.stdout + r.stderr):
        skip_without_device("player.first_ground", r.stdout + r.stderr)
    assert r.returncode == code, (args, r.returncode, r.stdout[-2500:], r.stderr[-2500:])
    return r.stdout if code == 0 else r.stdout + r.stderr


def add_object(folder, stable, name, components):
    scene = folder / ("scene.json" if (folder / "scene.json").exists() else "chunk.json")
    doc = json.loads(scene.read_text(encoding="utf-8"))
    (folder / "objects").mkdir(exist_ok=True)
    lid = "zzzzz" + name[0]
    (folder / "objects" / f"{lid}.json").write_text(json.dumps({"id": lid, "stable": stable, "name": name, "components": components, "children": []}), encoding="utf-8")
    doc["objects"].append(lid)
    scene.write_text(json.dumps(doc), encoding="utf-8")


def place(x, y, z):
    return {"position": [x, y, z], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]}


def damage(package):
    """Its length and time stay, a byte is wrong: nothing builds it again."""
    seen = package.stat()
    data = bytearray(package.read_bytes())
    data[len(data) // 2] ^= 0xFF
    package.write_bytes(data)
    os.utime(package, ns=(seen.st_atime_ns, seen.st_mtime_ns))


def built_player(out):
    for root, _, files in os.walk(out):
        for name in files:
            path = os.path.join(root, name)
            if (root.endswith("MacOS") or name.endswith(".exe") or sys.platform.startswith("linux") and "." not in name) and os.access(path, os.X_OK):
                return path
    raise AssertionError(f"no player under {out}")


def main():
    cli = sys.argv[1]
    platform_name = "macos" if sys.platform == "darwin" else ("windows" if sys.platform == "win32" else "linux")
    failures = []
    with temp_dir("first-ground") as tmp:
        home = pathlib.Path(tmp)
        project = home / "game"
        run([cli, "scene", "generate", project, "--world", "4x4", "--cell", "64", "--distribution", "4,4,4,4", "--entities", "60",
             "--colliders", "2,2,2,2", "--collider-total", "30", "--terrain", "129", "--paint", "4"])
        settings = json.loads((project / "project.json").read_text(encoding="utf-8"))
        for document in settings["documents"]:
            document["boot"] = document["name"] == "world"  # the built game has no --scene
        (project / "project.json").write_text(json.dumps(settings, indent=2), encoding="utf-8")
        world = project / "scenes" / "world"
        add_object(world / "chunks" / "001_001", "3585000000000001", "floor", {"Transform": place(96.0, 100.0, 96.0), "Collider": {"shape": "Box", "size": [20.0, 1.0, 20.0]}})
        add_object(world / "chunks" / "002_001", "3585000000000003", "next", {"Transform": place(160.0, 100.0, 96.0), "Collider": {"shape": "Box", "size": [20.0, 1.0, 20.0]}})
        add_object(world, "3585000000000002", "walker", {
            "Transform": place(96.0, FLOOR, 96.0), "CharacterMotor": {}, "StreamingSource": {"activate_radius": 1, "load_radius": 2}})
        source = project / "source"
        source.mkdir(exist_ok=True)
        (source / "FirstGround.csproj").write_text('<Project Sdk="Microsoft.NET.Sdk"><Import Project="$(JageCSharpDir)Jage.Game.targets" /></Project>', encoding="utf-8")
        (source / "FirstGround.cs").write_text(pathlib.Path(__file__).with_name("FirstGround.cs").read_text(encoding="utf-8"), encoding="utf-8")
        run([cli, "assets", "scan", "--project", project])
        run([cli, "script", "build", project])
        out = home / "built"
        run([cli, "build", project, "--platform", platform_name, "--out", out, "--development", "--coreclr", "--lock-wait", "600"], timeout=900)
        ways = {"play": [cli, "play", project, "--scene", "world", "--offscreen"], "built": [built_player(out), "--offscreen"]}
        for way, command in ways.items():
            for clock in (["--fixed-hz", "60"], []):
                name = way + (" by frame number" if clock else " on the wall clock")
                result = home / "walk.txt"
                result.unlink(missing_ok=True)
                env = dict(os.environ, JAGE_TEST_OUT=str(result), JAGE_USER_CACHE_DIR=str(home / "cache"))
                run([*command, "--stream", "world", "--size", "160x90", "--low-dpi", "--no-splash", "--frames", "200000", *clock], env)
                text = result.read_text(encoding="utf-8") if result.exists() else "no walk"
                print(f"{name}: {text.strip()!r}")
                lines = dict(l.split(" ", 1) for l in text.splitlines())
                if lines.get("ground") in (None, "none") or abs(float(lines["ground"]) - FLOOR) > 0.01 or float(lines.get("lowest", "-1e9")) < FLOOR - 0.05:
                    failures.append(name)
                if lines.get("world") != "world scenes/world True" or lines.get("heard") != "[>world]":
                    failures.append(name + ", the streamed world")
                if clock and lines.get("next") != "True":
                    failures.append(name + ", frame 1")
            report = json.loads(run([*ways[way], "--stream", "world", "--size", "160x90", "--low-dpi", "--no-splash", "--frames", "1",
                                     "--fixed-hz", "60", "--json"], env)) if way == "play" else None
            if report is not None:
                active = report["streaming"]["activations"]
                print(f"play, frame 1: {active} chunks active")
                if active < 9:
                    failures.append("frame 1")
        # first a chunk beside the start, whose loss ends no hold but the run, then the one under the character
        packages = project / "cache" / "streaming" / "world" / "client"
        for chunk in ("002_002", "001_001"):
            damaged = [p for p in packages.glob("*.jagechunk") if chunk in p.name]
            assert damaged, (chunk, sorted(p.name for p in packages.iterdir()))
            for package in damaged:
                damage(package)
            said = run([*ways["play"], "--stream", "world", "--size", "160x90", "--low-dpi", "--no-splash", "--frames", "200000"], env, code=3)
            if f"chunk {chunk} did not load" not in said:
                failures.append(f"the damaged chunk {chunk} is not named: " + said[-600:])
    assert not failures, failures


if __name__ == "__main__":
    main()
