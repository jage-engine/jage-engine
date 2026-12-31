"""player.project_settings: every setting of project.json reaches every host that names it (manual 11, "Project settings in every host"). One
project with a value of its own for each key a loader answers for runs in the editor, in jage play, in the player executable, as a server and
under jage script test; each writes what it runs with (JAGE_PROJECT_SETTINGS_REPORT), and a ball dropped in the three player hosts falls at the
project's gravity. Usage: project_settings.py <jage> <project> <TestGame.dll> <RunnerFixture.dll> [<player layout> <executable>]"""
import json
import os
import pathlib
import re
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools" / "ci"))
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402

cli, source, game, runner = sys.argv[1:5]
layout, exe = (sys.argv[5], sys.argv[6]) if len(sys.argv) > 6 and sys.argv[5] else ("", "")

# none of them the engine's own value
SETTINGS = {
    "time": {"base_rate_hz": 40},
    "physics": {"gravity": [0.0, -3.5, 0.0]},
    "ui": {"image_copy_bytes_per_frame": 5 << 20, "image_staging_bytes": 40 << 20, "system_font_weights": True},
    "audio": {"sample_rate": 44100, "dsp_buffer_size": 128, "real_voices": 40, "virtual_voices": 48, "binaural": True, "reverb_slots": 3, "surface_events_per_frame": 5,
              "sliding_pairs": 3, "contact_log": 512, "portal_depth": 2, "path_updates_per_frame": 5, "move_threshold": 0.5, "convolution": False,
              "speaker_layout": "5.1", "object_audio": True},
}
EXPECTED = {f"{section}.{key}": value for section, keys in SETTINGS.items() for key, value in keys.items()}
FALL = re.compile(r"the ball fell ([0-9.]+) m")
bad = []


def with_settings(project):
    file = project / "project.json"
    doc = json.loads(file.read_text(encoding="utf-8"))
    doc.setdefault("settings", {}).update(SETTINGS)
    file.write_text(json.dumps(doc), encoding="utf-8")


def run(host, command, folder, falls):
    report = folder / f"{host}.json"
    env = dict(os.environ, JAGE_PROJECT_SETTINGS_REPORT=str(report), JAGE_TESTGAME_HOOK="physics", HOME=str(folder / "user"), JAGE_USER_DATA_DIR=str(folder / "user"), JAGE_USER_CACHE_DIR=str(folder / "user-cache"), CI="1", JAGE_BATCH="1")
    r = subprocess.run([str(c) for c in command], cwd=str(folder), env=env, capture_output=True, text=True, timeout=240)
    out = r.stdout + r.stderr + "".join(f.read_text(encoding="utf-8", errors="replace") for f in (folder / "user").rglob("*player.log"))
    if r.returncode != 0:
        bad.append(f"{host}: exit {r.returncode}\n{out[-1500:]}")
    if falls:
        fell = FALL.search(out)
        # 19 steps at 40 a second: 0.42 m at 3.5 m/s2, 1.16 m at 9.81
        if fell is None or not 0.3 < float(fell.group(1)) < 0.55:
            bad.append(f"{host}: the ball fell {fell.group(1) + ' m' if fell else 'nowhere'}, not at the project's gravity\n{out[-600:] if fell is None else ''}")
        print(f"{host}: the ball fell {fell.group(1) if fell else '?'} m")
    if not report.is_file():
        bad.append(f"{host}: no report of its project settings")
        return
    doc = json.loads(report.read_text(encoding="utf-8"))
    if doc["host"] != host:
        bad.append(f"{host}: loaded its project as {doc['host'] or 'none'}")
    if doc["uncovered"]:
        bad.append(f"{host}: settings no loader names: {', '.join(doc['uncovered'])}")
    rows = doc["rows"]
    for name, row in rows.items():
        if (not row["loaded"] or len(row["hosts"]) != 5) and not row["note"] and row["covers"]:
            bad.append(f"{host}: the row {name} leaves hosts out and does not say why")
    here = {c for row in rows.values() if row["loaded"] and host in row["hosts"] for c in row["covers"]}
    checked = 0
    for key, value in EXPECTED.items():
        if key not in here and key.split(".")[0] not in here:
            continue
        got = doc["settings"].get(key)
        checked += 1
        if got != value and not (isinstance(value, float) and isinstance(got, (int, float)) and abs(got - value) < 1e-6):
            bad.append(f"{host}: {key} is {got}, the project says {value}")
    for key in doc["settings"]:
        if key not in EXPECTED:
            bad.append(f"{host}: {key} has no value in this test: give it one that is not the engine's own")
    print(f"{host}: {checked} settings as the project says")


with temp_dir("project-settings") as tmp:
    folder = pathlib.Path(tmp)
    project = copy_project(source, folder / "project")
    with_settings(project)
    frames = ["--headless", "--frames", "40", "--fixed-hz", "40"]
    run("play", [cli, "play", project, "--assembly", game, *frames], folder, True)
    run("server", [cli, "serve", project, "--assembly", game, "--frames", "40", "--fixed-hz", "40"], folder, True)
    run("editor", [cli, "edit", "play.start", "--project", project, "--scene", "Main"], folder, False)
    run("script-test", [cli, "script", "test", "--assembly", runner, "--project", project, "--filter", "RunnerRateOfTheProject"], folder, False)
    if layout:
        built = copy_project(layout, folder / "layout", layout=True)
        with_settings(built / "content")
        run("built", [built / exe, "--batch-mode", *frames], folder, True)
if bad:
    print("\n".join(bad))
    sys.exit(1)
