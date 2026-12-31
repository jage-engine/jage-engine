"""Play a short input script and compare every C# input frame with its trace; touches-cpp plays the touches through the C++ test game."""
import json
import pathlib
import subprocess
import sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402
from test_windows import window_mode, windows_allowed  # noqa: E402

cli, project, assembly, case, *tables = sys.argv[1:]
game = ["--module", assembly] if case == "touches-cpp" else ["--assembly", assembly]
case = "touches" if case == "touches-cpp" else case
if case == "names":
    keys, mouse, pad = (table.split(",") for table in tables)
    script, expected = [], []
    for frame in range(1, len(keys) + 3):
        i = frame - 2
        if 0 <= i < len(keys):
            script.append({"frame": frame, "key": keys[i]})
        if 0 <= i < len(mouse):
            script.append({"frame": frame, "click": [20, 20], "button": mouse[i]})
        if 0 <= i < len(pad):
            script.append({"frame": frame, "gamepad": {"id": 0, "frames": 1, "buttons": [pad[i]]}})
        expected.append(f"{frame}|" + "|".join(str(i) if 0 <= i < len(names) else "" for names in (keys, mouse, pad)))
elif case == "keys":
    script = [
        {"frame": 3, "down": "Z"}, {"frame": 3, "key": "Y"},
        {"frame": 3, "down": ";"}, {"frame": 4, "up": "Z"},
        {"frame": 4, "key": "1"}, {"frame": 5, "up": ";"},
        {"frame": 6, "key": "Left Shift"},
    ]
    states = ["00000", "00000", "66600", "11460", "00110", "00006", "00001", "00000"]
    expected = [f"{frame}|{state}|" for frame, state in enumerate(states, 1)]
elif case == "repress":
    script = [
        {"frame": 3, "down": "Left Shift"}, {"frame": 3, "key": "Z"},
        {"frame": 4, "key": "Z"}, {"frame": 6, "up": "Left Shift"},
    ]
    states = ["0|0|000|0", "0|0|000|0", "6|6|110|6", "7|7|110|4",
              "1|1|000|4", "0|0|000|1", "0|0|000|0", "0|0|000|0"]
    expected = [f"{frame}|{state}" for frame, state in enumerate(states, 1)]
elif case == "gamepads":
    script = [
        {"frame": 3, "gamepad": {"id": 0, "frames": 3, "buttons": ["South", "Guide", "DpadLeft"],
                                 "left-stick": [0.25, -0.5], "right-stick": [-1, 1], "left-trigger": 0.75, "right-trigger": 0.25}},
        {"frame": 3, "gamepad": {"id": 1, "frames": 2, "buttons": ["East"],
                                 "left-stick": [-0.5, 0.25], "right-stick": [1, -1], "left-trigger": 0.25, "right-trigger": 1}},
        {"frame": 4, "key": "Z"},
    ]
    rest = "1:0:0:0:0,0,0,0,0,0:00"
    a = "0.25,-0.5,-1,1,0.75,0.25"
    b = "-0.5,0.25,1,-1,0.25,1"
    states = [
        (rest, rest), (rest, rest),
        (f"1:16641:16641:0:{a}:60", f"1:2:2:0:{b}:06"),
        (f"1:16641:0:0:{a}:40", f"1:2:0:0:{b}:04"),
        (f"1:16641:0:0:{a}:40", "1:0:0:2:0,0,0,0,0,0:01"),
        ("1:0:0:16641:0,0,0,0,0,0:10", rest), (rest, rest), (rest, rest),
    ]
    expected = [f"{frame}|{first}|{second}|0" for frame, (first, second) in enumerate(states, 1)]
elif case == "touches":
    # offscreen, the HUD is laid out: finger 2 on the HUD's top left (held by the UI), finger 1 in game space; checked at the frames that change
    script = [
        {"frame": 30, "multi-touch": [{"press": {"id": 1, "position": [320, 180]}}, {"press": {"id": 2, "position": [20, 20]}}]},
        {"frame": 31, "multi-touch": [{"drag": {"id": 1, "from": [320, 180], "to": [520, 280], "frames": 20}},
                                      {"drag": {"id": 2, "from": [20, 20], "to": [60, 40], "frames": 20}}]},
        {"frame": 60, "release": {"id": 2, "position": [60, 40]}},
        {"frame": 70, "release": {"id": 1, "position": [520, 280]}},
    ]
    expected = {
        30: "30|1 Began 320,180;2 Began 20,20 ui;", 31: "31|1 Stationary 320,180;2 Stationary 20,20 ui;",
        50: "50|1 Moved 510,275;2 Moved 58,39 ui;", 60: "60|1 Stationary 520,280;2 Ended 60,40 ui;",
        61: "61|1 Stationary 520,280;", 70: "70|1 Ended 520,280;", 71: "71|",
    }
elif case == "steps":
    # the frame contract (manual 26, "Frames of an input script"): a key of frame 5 reaches step 5 and frame 5's Presentation; a dump at
    # frame 5 reads the world before frame 5 (four steps counted); a screenshot at the run's last frame is on disk when the run ends
    script = [{"frame": 5, "key": "Z"}, {"frame": 5, "dump": "<dump>"}, {"frame": 8, "screenshot": "<shot>"}]
    frames = [f"{frame}|{frame}|{frame - 1}|{1 if frame == 5 else 0}" for frame in range(1, 9)]
    expected = frames + [f"step {line}" for line in frames]
else:
    raise AssertionError(f"unknown input case {case}")
touches = case == "touches"
contract = case == "steps"
steps = 46 if touches else len(script)  # a drag counts each of its samples

with temp_dir("input") as folder:
    root = pathlib.Path(folder)
    path = root / "script.json"
    trace = root / "trace.txt"
    dump, shot = root / "dump.jsonl", root / "last.png"
    path.write_text(json.dumps(script).replace("<dump>", dump.as_posix()).replace("<shot>", shot.as_posix()), encoding="utf-8")
    def play(mode):
        return subprocess.run([cli, "play", project, *game, mode, "--frames", "700" if touches else "8" if contract else str(len(expected) + 4) if case == "names" else "12", "--fixed-hz", "60",
                               "--size", "640x360", "--input", str(path), "--json", "--", "--input-trace", case, str(trace)], capture_output=True, text=True, timeout=240)

    # the frame contract's trace and dump need no graphics device: headless, where the screenshot step's frame is never captured
    result = play("--offscreen" if touches else "--headless")
    if touches and "no native graphics device" in result.stdout + result.stderr:  # screen panels lay out only with a device
        print("skipped: no native graphics device")
        sys.exit(0)
    assert result.returncode == (0 if contract else 7), (result.returncode, result.stdout, result.stderr)
    shot_checked = "not checked: no native graphics device"
    if contract:
        counters = [json.loads(line)["components"]["TgStepCount"]["steps"] for line in dump.read_text(encoding="utf-8").splitlines()
                    if "TgStepCount" in json.loads(line).get("components", {})]
        assert counters == [4], f"the dump at frame 5 shows {counters} steps, not the 4 before frame 5"
        issues = json.loads(result.stdout)["issues"]
        assert not shot.exists() and [i for i in issues if i.startswith(f"warning player: screenshot {shot.as_posix()} was not written")], issues
        offscreen = play("--offscreen")
        if "no native graphics device" not in offscreen.stdout + offscreen.stderr:
            assert offscreen.returncode == 0, (offscreen.returncode, offscreen.stdout, offscreen.stderr)
            assert shot.is_file() and shot.read_bytes()[:8] == b"\x89PNG\r\n\x1a\n", f"the screenshot of the last frame was not written: {shot}"
            # mid-run, same-frame twin and last-frame screenshots alongside offline audio capture
            mid_a, mid_b, last_audio, wav = root / "mid-a.png", root / "mid-b.png", root / "last-audio.png", root / "audio.wav"
            audio_script = root / "audio-shots.json"
            audio_script.write_text(json.dumps([
                {"frame": 4, "screenshot": mid_a.as_posix()},
                {"frame": 4, "screenshot": mid_b.as_posix()},
                {"frame": 8, "screenshot": last_audio.as_posix()},
            ]), encoding="utf-8")
            with_audio = subprocess.run([
                cli, "play", project, *game, "--offscreen", "--frames", "8", "--fixed-hz", "60",
                "--size", "160x90", "--audio-device", "offline", "--audio-capture", str(wav),
                "--input", str(audio_script), "--json"
            ], capture_output=True, text=True, timeout=240)
            assert with_audio.returncode == 0, (with_audio.returncode, with_audio.stdout, with_audio.stderr)
            for p in (mid_a, mid_b, last_audio):
                assert p.is_file() and p.read_bytes()[:8] == b"\x89PNG\r\n\x1a\n", f"screenshot missing under audio capture: {p}"
            assert wav.is_file() and wav.stat().st_size > 44, f"offline audio wav missing: {wav}"
            shot_checked = "written offscreen (and with offline audio capture)"
    actual = trace.read_text(encoding="utf-8").splitlines()
    if touches:
        actual = {frame: actual[frame - 1] for frame in expected}
    assert actual == expected, f"{case} input trace differs\nactual: {actual}\nexpected: {expected}"
    report = json.loads(result.stdout)
    assert report["input_steps"] == steps, report
    if case == "names":
        if windows_allowed():
            path.write_text(json.dumps([{"frame": 4, "click": [20, 20], "button": "Back"},
                                        {"frame": 5, "click": [30, 30], "button": "Forward"}]), encoding="utf-8")
            sides = root / "sides.txt"
            native = subprocess.run([cli, "play", project, *game, *window_mode(), "--native-input", "--frames", "12", "--fixed-hz", "60",
                                     "--size", "640x360", "--input", str(path), "--", "--input-trace", "sides", str(sides)],
                                    capture_output=True, text=True, timeout=120)
            assert native.returncode == 7, (native.returncode, native.stdout, native.stderr)
            actual = sides.read_text(encoding="utf-8").splitlines()
            states = ["000", "000", "000", "600", "160", "010", "000", "000"]
            assert actual == [f"{i}|{state}" for i, state in enumerate(states, 1)], actual
        else:
            print("No window requested. The native side button trace runs in the GUI suite.")
        print(f"Checked {len(keys)} keys, {len(mouse)} mouse buttons and {len(pad)} gamepad buttons")
        sys.exit(0)
    print(f"{case} through {game[0]}: {'seven checked frames of 600' if touches else f'eight frames and eight steps, the dump before frame 5, the last frame unwritten headless and said, {shot_checked}' if contract else 'eight exact C# input frames'}")
