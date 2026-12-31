"""Generate a private streamed Play benchmark. Pass the built jage executable."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import zlib


def texture(path, seed):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))

    header = struct.pack(">IIBBBBB", 512, 512, 8, 2, 0, 0, 0)
    pixels = bytearray()
    for y in range(512):
        pixels.append(0)
        for x in range(512):
            seed = (1664525 * seed + 1013904223) & 0xffffffff
            pixels.extend((seed >> 24, x // 2, y // 2))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
                     + chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b""))


def generate(app, root):
    root = root.resolve()
    if root.exists():
        raise SystemExit(f"JAGE_LARGE_WORLD must be a new directory: {root}")
    models = Path(__file__).resolve().parents[1] / "engine/assets/tests/fixtures/model"
    inputs = root.with_name(root.name + "-inputs")
    inputs.mkdir(parents=True)
    palette = ["--render", models / "scene.glb"]
    for i in range(70):
        path = inputs / f"paint-{i}.png"
        texture(path, i + 1)
        palette.extend(["--render", path])
    subprocess.run([app, "scene", "generate", root, "--world", "49x49", "--cell", "64",
                    "--distribution", "4,6,9,12", "--entities", "10000", "--colliders", "1,1,1,1",
                    "--collider-total", "2401", "--terrain", "33", "--paint", "4",
                    "--seed", "1874", "--render-copies", "1", *palette], check=True)
    layers = root / "assets/terrain_layers"
    layers.mkdir()
    table = []
    for i in range(4):
        name = f"ground-{i}.png"
        texture(layers / name, 501 + i)
        table.append({"index": i, "albedo": name, "tile_size": 8.0})
    (layers / "layers.json").write_text(json.dumps({"layers": table}), encoding="utf-8")
    project = root / "project.json"
    data = json.loads(project.read_bytes())
    settings = data.setdefault("settings", {})
    settings["streaming"] = {"client": {"world": "world", "terrain_layers": "assets/terrain_layers/layers.json"}}
    project.write_text(json.dumps(data, indent=2), encoding="utf-8")
    world = root / "scenes/world"
    camera, = (world / "objects").glob("*.json")
    eye = json.loads(camera.read_bytes())
    components = eye["components"]
    components["Transform"]["position"] = [1500.0, 80.0, 1500.0]
    components["Camera"] = {}
    components["StreamingSource"] = {"activate_radius": 3, "load_radius": 4}
    camera.write_text(json.dumps(eye, indent=2), encoding="utf-8")
    chunks = [d for d in (world / "chunks").iterdir() if d.is_dir()]
    def mesh_count(node):
        return int("MeshRenderer" in node["components"]) + sum(mesh_count(child) for child in node.get("children", []))

    props = sum(mesh_count(json.loads(f.read_bytes())) for d in chunks for f in (d / "objects").glob("*.json"))
    if len(chunks) != 2401 or props != 10000:
        raise SystemExit("Incorrect chunk or object count")
    for d in chunks:
        for tile in ("terrain.heights", "terrain.paint"):
            if not (d / tile).stat().st_size:
                raise SystemExit(f"Empty {tile} in {d}")
    subprocess.run([app, "assets", "scan", "--project", root], check=True)
    subprocess.run([app, "streaming", "index", root, "world"], check=True)
    print(f"Generated 10000 props on 2401 terrain tiles in {root}")


if __name__ == "__main__":
    if len(sys.argv) != 2 or not os.getenv("JAGE_LARGE_WORLD"):
        raise SystemExit("Set JAGE_LARGE_WORLD to a fresh folder and pass the jage executable")
    generate(Path(sys.argv[1]).resolve(strict=True), Path(os.environ["JAGE_LARGE_WORLD"]))
