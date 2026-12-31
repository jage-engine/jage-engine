"""Deterministic active device class and prompt glyph trace through jage play --headless (manual 13, 22, 26)."""
import json
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

cli, project, assembly = sys.argv[1:]

# Script with no rebind active: key at frame 3, letter pad at frame 6, pin-class keyboard-mouse at frame 9, unpin at frame 11.
script = [
    {"frame": 3, "key": "E"},
    {"frame": 6, "gamepad": {"id": 0, "frames": 1, "class": "gamepad-letters", "buttons": ["South"]}},
    {"frame": 9, "pin-class": "keyboard-mouse"},
    {"frame": 11, "pin-class": "none"},
]

expected = [
    "1|KeyboardMouse||key/space|Space|47.0",
    "2|KeyboardMouse||key/space|Space|47.0",
    "3|KeyboardMouse||key/space|Space|47.0",
    "4|KeyboardMouse||key/space|Space|47.0",
    "5|KeyboardMouse||key/space|Space|47.0",
    "6|GamepadLetters|KeyboardMouse->GamepadLetters|pad/south|A|20.0",
    "7|GamepadLetters||pad/south|A|20.0",
    "8|GamepadLetters||pad/south|A|20.0",
    "9|KeyboardMouse|GamepadLetters->KeyboardMouse|key/space|Space|47.0",
    "10|KeyboardMouse||key/space|Space|47.0",
    "11|GamepadLetters|KeyboardMouse->GamepadLetters|pad/south|A|20.0",
    "12|GamepadLetters||pad/south|A|20.0",
]

with temp_dir("input-glyphs") as folder:
    root = pathlib.Path(folder)
    script_path = root / "glyphs.json"
    script_path.write_text(json.dumps(script), encoding="utf-8")

    def run_once(name):
        trace = root / f"{name}.txt"
        result = subprocess.run(
            [
                cli, "play", project, "--assembly", assembly, "--headless",
                "--frames", "20", "--fixed-hz", "60", "--size", "1280x800",
                "--input", str(script_path), "--json", "--",
                "--input-trace", "glyphs", str(trace),
            ],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=240,
        )
        assert result.returncode == 7, (result.returncode, result.stdout, result.stderr)
        return trace.read_bytes()

    bytes1 = run_once("run1")
    bytes2 = run_once("run2")
    assert bytes1 == bytes2, f"glyph trace not deterministic across two runs\nrun1:\n{bytes1!r}\nrun2:\n{bytes2!r}"
    actual = bytes1.decode("utf-8").splitlines()
    assert actual == expected, f"glyph trace differs\nactual:   {actual}\nexpected: {expected}"
    print("player.input_glyphs: 12 exact frames (keyboard -> letters pad -> pin -> unpin), byte-equal across two runs")
