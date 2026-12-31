"""A four-button menu above a clickable screen, with one continuous player input trace."""
import json
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402


def pad(frame, button, frames=1):
    return {"frame": frame, "gamepad": {"id": 0, "frames": frames, "buttons": [button]}}


cli, project, assembly = sys.argv[1:]
script = [
    pad(3, "DpadRight"), pad(5, "DpadDown"),
    {"frame": 7, "gamepad": {"id": 1, "frames": 1, "left-stick": [-1, 0]}},
    {"frame": 9, "gamepad": {"id": 1, "frames": 1, "left-stick": [0, 1]}},
    pad(11, "RightShoulder"), pad(13, "LeftShoulder"), pad(15, "South", 2), pad(18, "East", 2),
    # At 60 Hz a 31-frame hold moves on the press and again 24 and 30 frames into the hold.
    pad(21, "DpadRight", 31), {"frame": 52, "down": "Left Arrow"}, {"frame": 77, "up": "Left Arrow"},
    {"frame": 78, "click": [20, 20]}, {"frame": 80, "press": {"id": 3, "position": [20, 20]}},
    {"frame": 81, "release": {"id": 3, "position": [20, 20]}}, {"frame": 84, "click": [20, 20]},
]
expected = "a Right b Down d Left c Up a b a submit a cancel Right b Right Right Left a Left below"
with temp_dir("navigation") as folder:
    root = pathlib.Path(folder)
    source, trace = root / "input.json", root / "navigation.txt"
    source.write_text(json.dumps(script), encoding="utf-8")
    result = subprocess.run([cli, "play", project, "--assembly", assembly, "--headless", "--frames", "95",
                             "--fixed-hz", "60", "--size", "400x300", "--input", str(source), "--json", "--",
                             "--input-trace", "navigation", str(trace)], capture_output=True, text=True, timeout=240)
    assert result.returncode == 7, (result.returncode, result.stdout, result.stderr)
    actual = trace.read_text(encoding="utf-8")
    assert actual == expected, f"screen navigation: {actual!r}, expected {expected!r}"
    print(actual)
