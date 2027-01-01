"""Draw the station by command, run it offscreen and build a local player in a new folder."""
import argparse
import json
import math
import os
import re
import shutil
import struct
import zlib
from pathlib import Path
import subprocess
import sys


def save(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jage", type=Path)
    parser.add_argument("folder", type=Path, nargs="?")
    parser.add_argument("--views", type=Path)
    args = parser.parse_args()
    engine = args.jage.resolve()
    views = args.views or engine.parents[1] / "engine/roads/tests" / ("jage_rail_render_tests" + engine.suffix)
    if args.folder:
        station_game(engine, args.folder.resolve(), views)
    else:
        with temp_dir("rail-game") as folder:
            station_game(engine, Path(folder) / "station", views)


def station_game(engine, root, views):
    root.mkdir(exist_ok=False, parents=True)
    game = root / "RailTrip"

    def run(*command):
        print(engine, *command, flush=True)
        result = subprocess.run([engine, *command], cwd=root, stdout=subprocess.PIPE, text=True, encoding="utf-8")
        if result.returncode:
            print(result.stdout)
            result.check_returncode()
        return result.stdout

    run("new", "RailTrip", "--folder", game)
    roads = game / "roads"
    roads.mkdir(exist_ok=True)
    network = roads / "station.network.json"
    save(network, {"format": "jage-network", "version": 1, "ways": []})
    station = json.loads(Path(__file__).with_name("station.network.json").read_bytes())
    edits = [{"op": "add", "list": key, "value": row} for key in ("ways", "stretches") for row in station[key]]
    save(root / "draw.json", edits)
    report = json.loads(run("network", "railway", network, "14", "draw.json"))
    assert report["ok"] and len(report["switches"]) == 2 and len(report["crossings"]) == 1
    assert report["trains"][0]["travel"] == 250 and report["trains"][0]["speed"] == 0
    assert report["trains"][0]["path"] == ["main", "loop", "main"]
    save(network, report["hand"])
    save(root / "station.json", report)
    material = game / "assets/materials/ground.material.json"
    ground = json.loads(material.read_bytes())
    texture = "materials/meadow.png"
    subprocess.run([views, "meadow", game / "assets" / texture], check=True)
    manifest = game / "assets.manifest.json"
    assets = json.loads(manifest.read_bytes())
    assets["entries"].append({"id": "41fcda81f6cc0015", "path": texture, "licence": "Apache-2.0"})
    save(manifest, assets)
    ground["textures"]["_BaseMap"] = texture
    ground["properties"]["_BaseMap_ST"] = [0.25, 0.25, 0, 0]
    ground["properties"]["_BaseColor"] = [0.23, 0.29, 0.137, 1.0]
    ground["properties"]["_Smoothness"] = 0.07
    save(material, ground)
    scene = game / "scenes/main"
    header = json.loads((scene / "scene.json").read_bytes())
    header["singletons"]["Environment"]["ambient_intensity"] = 2.2
    header["objects"] = ["aaaaab", "aaaaac", "aaaaaf", "aaaaah"]
    save(scene / "scene.json", header)
    unused = root / "unused"
    unused.mkdir()
    for path in (scene / "objects").glob("*.json"):
        if path.stem not in header["objects"]:
            path.rename(unused / path.name)
    for name in header["objects"]:
        path = scene / "objects" / (name + ".json")
        obj = json.loads(path.read_bytes())
        if obj["name"] == "Ground":
            obj["components"]["Transform"]["position"] = [275, -0.61, 0]
        if obj["name"] == "Sun":
            light = obj["components"]["Light"]
            light["intensity"] = 2.2 * math.pi * 1.2 * 32768
            light["color"] = [1, 0.94, 0.82, 1]
            pitch, yaw = math.radians(-40), math.radians(47)
            c, s = math.cos(pitch / 2), math.sin(pitch / 2)
            obj["components"]["Transform"]["rotation"] = [
                s * math.cos(yaw / 2), c * math.sin(yaw / 2), -s * math.sin(yaw / 2), c * math.cos(yaw / 2)]
        if obj["name"] == "Camera":
            transform = obj["components"]["Transform"]
            obj["components"]["Camera"]["ev100"] = 15.45
            transform["position"] = [236, 7, 9]
            pitch, yaw = math.radians(-13), math.radians(-53)
            c, s = math.cos(pitch / 2), math.sin(pitch / 2)
            transform["rotation"] = [s * math.cos(yaw / 2), c * math.sin(yaw / 2), -s * math.sin(yaw / 2), c * math.cos(yaw / 2)]
        save(path, obj)
    source = game / "source/Game.cs"
    code = source.read_text(encoding="utf-8")
    start = code.index("game.Add(new SpinSystem());")
    end = code.index("game.Add(new CreditsSystem());") + len("game.Add(new CreditsSystem());")
    source.write_text(code[:start] + "game.Add(new Station());" + code[end:], encoding="utf-8")
    system = Path(__file__).with_name("Station.cs.in").read_text(encoding="utf-8")
    (game / "source/Station.cs").write_text(system.replace("$NETWORK", json.dumps(report["hand"])), encoding="utf-8")
    print(run("script", "build", game))
    frame = root / "station.rgba"
    os.environ["JAGE_RAIL_FRAME"] = str(frame)
    played = run("play", game, "--offscreen", "--frames", "3600", "--fixed-hz", "30",
                 "--size", "1920x1080", "--fail-on", "error")
    del os.environ["JAGE_RAIL_FRAME"]
    pixels = frame.read_bytes()
    assert len(pixels) == 1920 * 1080 * 4

    def chunk(name, body):
        return struct.pack(">I", len(body)) + name + body + struct.pack(">I", zlib.crc32(name + body))

    rows = b"".join(b"\0" + pixels[i:i + 7680] for i in range(0, len(pixels), 7680))
    header = struct.pack(">2I5B", 1920, 1080, 8, 6, 0, 0, 0)
    (root / "station.png").write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
                                        chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))
    print(played)
    count = re.search(r"(\d+) entities", played)
    assert count and int(count.group(1)) > 100, "The scene must contain the streamed track and its sleeper instances."
    with (root / "station.png").open("rb") as picture:
        assert picture.read(24)[16:] == (1920).to_bytes(4, "big") + (1080).to_bytes(4, "big")
    assert (root / "station.png").stat().st_size > 100000
    if os.environ.get("JAGE_ROADS_PICTURES"):
        shutil.copyfile(root / "station.png", Path(os.environ["JAGE_ROADS_PICTURES"]) / "rail-station.png")
    platform = {"darwin": "macos", "win32": "windows", "linux": "linux"}[sys.platform]
    print(run("build", game, "--platform", platform, "--out", root / "build", "--development", "--coreclr"))
    print("Station complete", flush=True)


if __name__ == "__main__":
    main()
