"""The worst frames in the zone report line up with the zero-based frame CSV."""
import csv
import json
import os
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools" / "ci"))
from graphics_device import device_declared  # noqa: E402
from test_temp import temp_dir  # noqa: E402

cli, project, assembly = sys.argv[1:]
with temp_dir("slow-frames") as folder:
    root = pathlib.Path(folder).resolve()
    env = dict(os.environ, HOME=str(root), APPDATA=str(root), XDG_DATA_HOME=str(root), JAGE_USER_CACHE_DIR=str(root / "cache"), JAGE_USER_DATA_DIR=str(root / "data"))
    zones, times = root / "zones.json", root / "frames.csv"

    def run(frames, *options, graphics=False, profile=True):
        mode = ["--offscreen", "--size", "320x180"] if graphics else ["--headless"]
        capture = ["--zones", str(zones)] if profile else []
        result = subprocess.run([cli, "play", project, "--assembly", assembly, *mode, "--frames", str(frames),
                                 "--fixed-hz", "60", *capture, *options],
                                env=env, capture_output=True, text=True, timeout=180 if graphics else 60)
        if graphics and result.returncode == 3 and "no native graphics device" in result.stdout + result.stderr:
            assert not device_declared(), result.stderr[-1500:]
            print("No native graphics device for the gate timing check.")
            return None
        assert result.returncode == 0, (result.returncode, result.stdout[-1500:], result.stderr[-1500:])
        return json.loads(zones.read_text(encoding="utf-8")) if profile else result

    def check_waits(count, graphics):
        names = ["wait_render_ms", "open_frame_ms", "drawable_ms", "serial_present_ms", "pace_ms"]
        with times.open(encoding="utf-8") as file:
            reader = csv.DictReader(file)
            assert reader.fieldnames[-7:] == ["read_packages", "background_chunks", *names], reader.fieldnames
            samples = list(reader)
        assert [int(r["frame"]) for r in samples] == list(range(count))
        for r in samples:
            waits = [float(r[k]) for k in names]
            assert all(t >= 0 for t in waits) and sum(waits) <= float(r["ms"]) + 0.00001, r
            assert float(r["drawable_ms"]) == float(r["pace_ms"]) == 0, r
            if not graphics:
                assert sum(waits) == 0, r
        if graphics:
            assert any(float(r["open_frame_ms"]) > 0 for r in samples), samples[0]
        print("Checked per-frame waits on", count, "frames, graphics:", graphics)

    table = run(65, "--frame-times", str(times))
    check_waits(65, False)
    assert table["complete"] and table["first_frame"] == 30
    with times.open(encoding="utf-8") as file:
        eligible = [(int(r["frame"]), float(r["ms"])) for r in csv.DictReader(file) if int(r["frame"]) >= 30]
    top = sorted(eligible, key=lambda row: -row[1])[:10]
    rows = table["slow_frames"]
    assert [(r["frame"], round(r["ms"], 6)) for r in rows] == top, ([(r["frame"], r["ms"]) for r in rows], top)
    assert all(r["zones_ms"]["player.frame"] > 0 for r in rows)
    with times.open(encoding="utf-8") as file:
        by_cpu = [(int(r["frame"]), float(r["frame_cpu_ms"])) for r in csv.DictReader(file) if int(r["frame"]) >= 30]
    cpu_rows = table["slow_cpu_frames"]
    assert [(r["frame"], round(r["frame_cpu_ms"], 6)) for r in cpu_rows] == sorted(by_cpu, key=lambda row: -row[1])[:10]
    assert all(r["zones_cpu_ms"].get("player.frame", 0) <= r["frame_cpu_ms"] + 0.00001 for r in rows + cpu_rows)
    partial = run(33)
    assert sorted(r["frame"] for r in partial["slow_cpu_frames"]) == [30, 31, 32]
    assert sorted(r["frame"] for r in partial["slow_frames"]) == [30, 31, 32]
    early = run(16)
    assert not early["complete"] and not early["slow_frames"] and not early["slow_cpu_frames"] and not early["zones"]
    print("Zone costs match the ten longest CSV frames. Three measured frames and warmup alone give three and zero rows.")
    rendered = run(65, graphics=True)
    if rendered is not None:
        paths = ["player.frame/player.gate/" + name for name in ("wait-render", "open-frame", "apply-staged")]
        calls = {row["path"]: row["calls_per_frame"] for row in rendered["zones"]}
        # The table also includes the drain after the last game frame.
        counts = {p: calls.get(p, 0) * rendered["frames"] for p in paths}
        assert all(abs(n - 35) < 0.00001 for n in counts.values()), counts
        for frame in rendered["slow_frames"]:
            totals = frame["zones_ms"]
            assert 0 <= sum(totals.get(path, 0) for path in paths) <= totals["player.frame/player.gate"] + 0.00001
        print("Each captured game frame measures render wait, device frame opening and staged work.")
        times.unlink()
        assert run(35, "--frame-times", str(times), graphics=True, profile=False) is not None
        check_waits(35, True)
