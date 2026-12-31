"""A picture of a run behind the splash is the splash on the screen, not the game's hidden frame: --screenshot and an input script's screenshot,
offscreen, on the wall clock and on a fixed one (manual 26, "Capture a frame without a window")."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import zlib

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from graphics_device import no_device, skip_without_device  # noqa: E402
from png_pixels import read_png_rgba  # noqa: E402
from test_temp import temp_dir  # noqa: E402

cli = Path(sys.argv[1]).resolve()
LEFT, RIGHT = (200, 40, 40), (40, 40, 200)
WIDTH, HEIGHT = 320, 180


def two_halves():
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    row = b"\0" + bytes(LEFT) * (WIDTH // 2) + bytes(RIGHT) * (WIDTH // 2)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", WIDTH, HEIGHT, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(row * HEIGHT, 1)) + chunk(b"IEND", b""))


def shows_splash(path):
    width, height, pixels = read_png_rgba(str(path))
    assert (width, height) == (WIDTH, HEIGHT), (path, width, height)
    seen = [tuple(pixels[(y * width + x) * 4:(y * width + x) * 4 + 3]) for y in (8, 90, 170) for x in (20, 300)]
    return all(abs(a - b) <= 2 for i, pixel in enumerate(seen) for a, b in zip(pixel, RIGHT if i % 2 else LEFT)), seen


with temp_dir("player-splash-picture") as folder:
    root = Path(folder).resolve()
    home = root / "profile"
    home.mkdir()
    env = dict(os.environ, HOME=str(home), JAGE_USER_CACHE_DIR=str(home / "cache"), JAGE_USER_DATA_DIR=str(home / "data"),
               XDG_DATA_HOME=str(home), LOCALAPPDATA=str(home), APPDATA=str(home))
    project = root / "Harbour"

    def run(*args):
        p = subprocess.run([cli, *args], cwd=root, env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=240)
        if p.returncode == 3 and no_device(p.stdout):
            skip_without_device("the splash's picture", p.stdout)
        assert p.returncode == 0, ([str(a) for a in args], p.returncode, p.stdout[-4000:])
        return p.stdout

    run("new", "Harbour", "--framework", "--folder", project)
    for path in (project / "source").glob("*.cs"):
        path.unlink()
    (project / "splash").mkdir()
    (project / "splash/start.png").write_bytes(two_halves())
    config = json.loads((project / "project.json").read_text(encoding="utf-8"))
    config["settings"]["splash"] = dict(show_splash=True, animation="Static", show_engine_logo=False, overlay_opacity=0, blur_background=False,
                                        background_image="splash/start.png", minimum_seconds=2)
    (project / "project.json").write_text(json.dumps(config), encoding="utf-8")

    last, early, script = root / "last.png", root / "early.png", root / "input.json"
    script.write_text(json.dumps([dict(frame=2, screenshot=str(early))]), encoding="utf-8")

    def play(*more):
        for path in (last, early):
            path.unlink(missing_ok=True)
        run("play", project, "--offscreen", "--size", f"{WIDTH}x{HEIGHT}", "--screenshot", last, "--frames", "5", "--input", script, *more)

    for clock in ([], ["--fixed-hz", "60"]):
        play("--splash", *clock)
        for path in (last, early):
            whole, seen = shows_splash(path)
            assert whole, (clock, path.name, seen)
    play("--fixed-hz", "60")
    assert not shows_splash(last)[0] and not shows_splash(early)[0]
