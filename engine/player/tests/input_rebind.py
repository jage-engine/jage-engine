"""Deterministic pad-only interactive rebinding through jage play --headless at 1280x800 (manual 22, Rebinding)."""
import json
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

cli, project, assembly = sys.argv[1:]

# Pad-only script: frame 3 South opens the controls row rebind; frame 5-6 East completes it and stays held;
# frame 7 releases; frame 8 presses East again on the newly bound action.
script = [
    {"frame": 3, "gamepad": {"id": 0, "frames": 1, "buttons": ["South"]}},
    {"frame": 5, "gamepad": {"id": 0, "frames": 2, "buttons": ["East"]}},
    {"frame": 8, "gamepad": {"id": 0, "frames": 1, "buttons": ["East"]}},
]

expected = [
    "1|<Gamepad>/buttonSouth|0|0|0|none|0|0",
    "2|<Gamepad>/buttonSouth|0|0|0|none|0|0",
    "3|<Gamepad>/buttonSouth|0|0|0|Waiting|1|0",
    "4|<Gamepad>/buttonSouth|0|0|0|Waiting|1|0",
    "5|<Gamepad>/buttonSouth|0|0|0|Waiting|1|0",
    "6|<Gamepad>/buttonEast|1|0|0|Completed|1|1",
    "7|<Gamepad>/buttonEast|0|0|1|Completed|1|1",
    "8|<Gamepad>/buttonEast|1|1|0|Completed|1|1",
    "9|<Gamepad>/buttonEast|0|0|1|Completed|1|1",
    "10|<Gamepad>/buttonEast|0|0|0|Completed|1|1",
]

with temp_dir("input-rebind") as folder:
    root = pathlib.Path(folder)
    script_path = root / "rebind.json"
    script_path.write_text(json.dumps(script), encoding="utf-8")

    def run_once(name):
        trace = root / f"{name}.txt"
        result = subprocess.run(
            [
                cli, "play", project, "--assembly", assembly, "--headless",
                "--frames", "20", "--fixed-hz", "60", "--size", "1280x800",
                "--input", str(script_path), "--json", "--",
                "--input-trace", "rebind", str(trace),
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
    assert bytes1 == bytes2, f"rebind trace not deterministic across two runs\nrun1:\n{bytes1!r}\nrun2:\n{bytes2!r}"
    actual = bytes1.decode("utf-8").splitlines()
    assert actual == expected, f"rebind trace differs\nactual:   {actual}\nexpected: {expected}"
    print("player.input_rebind: 10 exact pad-only frames at 1280x800, byte-equal across two runs")
