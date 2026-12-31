"""Script-created render objects (mesh, material, texture, render texture, property block) never hit assets.manifest.json in unbuilt or built runs (manual 22, "Rendering")."""
import json
import os
import pathlib
import re
import subprocess
import sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from graphics_device import no_device, skip_without_device  # noqa: E402

cli, project, assembly = sys.argv[1:4]
layout, exe = (sys.argv[4], sys.argv[5]) if len(sys.argv) > 5 and sys.argv[4] else ("", "")
MISSING = re.compile(r"asset [0-9a-f]+ missing:|no entry in .*assets\.manifest\.json")

# 1. Unbuilt project via jage play --offscreen
env = dict(os.environ, JAGE_TESTGAME_HOOK="script-render-objects")
unbuilt = subprocess.run(
    [cli, "play", project, "--assembly", assembly, "--offscreen", "--fixed-hz", "60", "--frames", "10", "--size", "320x180", "--json"],
    env=env, capture_output=True, text=True, timeout=180,
)
if unbuilt.returncode == 3 and no_device(unbuilt.stdout + unbuilt.stderr):
    skip_without_device("player.script_render_objects", unbuilt.stdout + unbuilt.stderr)
assert unbuilt.returncode == 0, (unbuilt.returncode, unbuilt.stdout[-2000:], unbuilt.stderr[-2000:])
report = json.loads(unbuilt.stdout)
issues = report.get("issues", [])
bad_unbuilt = [line for line in issues if MISSING.search(line)]
assert not bad_unbuilt and not MISSING.search(unbuilt.stderr), (bad_unbuilt, unbuilt.stderr[-2000:])

# 2. Save in process 1, end process, restore in process 2 (+ foreign script-local id one-time warning)
with temp_dir("script-record") as tmp:
    rec = pathlib.Path(tmp) / "ship.record.json"
    env_save = dict(os.environ, JAGE_TESTGAME_HOOK="script-render-objects", JAGE_SCRIPT_RENDER_RECORD_PATH=str(rec), JAGE_SCRIPT_RENDER_RECORD_MODE="save")
    r_save = subprocess.run(
        [cli, "play", project, "--assembly", assembly, "--offscreen", "--fixed-hz", "60", "--frames", "4", "--size", "320x180", "--json"],
        env=env_save, capture_output=True, text=True, timeout=180,
    )
    assert r_save.returncode == 0 and rec.is_file(), (r_save.returncode, r_save.stdout[-2000:], r_save.stderr[-2000:])
    assert not MISSING.search(r_save.stdout) and not MISSING.search(r_save.stderr), (r_save.stdout[-2000:], r_save.stderr[-2000:])
    env_restore = dict(os.environ, JAGE_TESTGAME_HOOK="script-render-objects", JAGE_SCRIPT_RENDER_RECORD_PATH=str(rec), JAGE_SCRIPT_RENDER_RECORD_MODE="restore")
    r_restore = subprocess.run(
        [cli, "play", project, "--assembly", assembly, "--offscreen", "--fixed-hz", "60", "--frames", "10", "--size", "320x180", "--json"],
        env=env_restore, capture_output=True, text=True, timeout=180,
    )
    assert r_restore.returncode == 0, (r_restore.returncode, r_restore.stdout[-2000:], r_restore.stderr[-2000:])
    rep2 = json.loads(r_restore.stdout)
    issues2 = rep2.get("issues", [])
    bad2 = [line for line in issues2 if MISSING.search(line) or "restored record kept script-local ids" in line]
    assert not bad2 and not MISSING.search(r_restore.stderr), (bad2, r_restore.stderr[-2000:])
    all_lines = issues2 + r_restore.stderr.splitlines()
    foreign_mesh = [line for line in all_lines if "MeshRenderer.mesh" in line and "another process" in line]
    foreign_mat = [line for line in all_lines if "MeshRenderer.material" in line and "another process" in line]
    assert len(foreign_mesh) >= 1 and len(foreign_mat) >= 1, (foreign_mesh, foreign_mat, issues2, r_restore.stderr[-2000:])

# 3. Built player from the prebuilt testgame layout
built_checked = False
if layout and exe:
    player = pathlib.Path(layout) / exe
    assert player.is_file(), f"built player not found at {player}"
    with temp_dir("script-render") as tmp:
        home = pathlib.Path(tmp)
        penv = dict(os.environ, JAGE_TESTGAME_HOOK="script-render-objects", HOME=str(home), APPDATA=str(home), XDG_DATA_HOME=str(home), XDG_CONFIG_HOME=str(home), JAGE_USER_CACHE_DIR=str(home / "cache"), JAGE_USER_DATA_DIR=str(home / "data"))
        run = subprocess.run(
            [str(player), "--offscreen", "--batch-mode", "--frames", "10", "--fixed-hz", "60", "--size", "320x180", "--low-dpi"],
            cwd=str(home), env=penv, capture_output=True, text=True, timeout=180,
        )
        log_text = ""
        for log in home.rglob("*player.log"):
            log_text += log.read_text(encoding="utf-8", errors="replace")
        combined = run.stdout + "\n" + run.stderr + "\n" + log_text
        assert run.returncode == 0, (run.returncode, combined[-2000:])
        assert not MISSING.search(combined), f"built player reported missing asset:\n{combined[-2000:]}"
        built_checked = True

print(f"script render objects: unbuilt 0 missing-asset warnings, two-process save/restore + foreign warning verified (built checked={built_checked})")
