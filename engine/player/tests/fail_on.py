"""A run's diagnostics from Warning up in its issues and counts, and the fail level that turns them into exit code 6 (manual 26, "Issues and the exit code")."""
import json
import os
import pathlib
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402

cli, project, assembly = sys.argv[1:]


def play(hook, *options, folder=project):
    env = dict(os.environ, JAGE_TESTGAME_HOOK=hook)
    result = subprocess.run([cli, "play", folder, "--assembly", assembly, "--headless", "--fixed-hz", "60", "--frames", "30", "--json", *options],
                            env=env, capture_output=True, text=True, timeout=90)
    report = json.loads(result.stdout) if result.stdout.startswith("{") else {}
    return result.returncode, report, result


code, report, result = play("missing-clip")
assert code == 0, (code, result.stderr[-2000:])
clip = [line for line in report["issues"] if line.startswith("warning audio: clip ") and "key not in the manifest" in line]
assert len(clip) == 1 and report["warnings"] >= 1 and report["fail_on"] == "none", report["issues"]
assert play("missing-clip", "--fail-on", "warning")[0] == 6, "a warning at the fail level warning did not end the run with 6"
assert play("missing-clip", "--fail-on", "error")[0] == 0, "a warning ended a run whose fail level is error"
assert play("missing-clip", "--fail-on", "loud")[0] == 2, "an unknown --fail-on level was not refused with 2"
assert play("missing-clip-quit", "--fail-on", "warning")[0] == 7, "the game's own exit code did not stay at the fail level warning"
# start order: OnCreate runs before boot scenes, OnStart runs once after boot scenes load and before OnUpdate
with temp_dir("boot-order") as bdir:
    out_file = pathlib.Path(bdir) / "boot-order.txt"
    env = dict(os.environ, JAGE_TESTGAME_HOOK="boot-order", JAGE_BOOT_ORDER_OUT=str(out_file))
    bo = subprocess.run([cli, "play", project, "--assembly", assembly, "--headless", "--fixed-hz", "60", "--frames", "10", "--json"],
                        env=env, capture_output=True, text=True, timeout=90)
    assert bo.returncode == 0 and out_file.is_file(), (bo.returncode, bo.stderr[-2000:])
    kv = dict(line.split("=", 1) for line in out_file.read_text(encoding="utf-8").splitlines() if "=" in line)
    assert kv["create_cameras"] == "0", kv
    assert kv["start_cameras"] == "1" and kv["start_lights"] == "1", kv
    assert kv["start_calls"] == "1" and kv["updates_before_start"] == "0" and int(kv["updates"]) >= 3, kv

# OnStart fault: exit 5, listed once in issues, OnUpdate never runs after OnStart threw
code, report, result = play("onstart-throws")
start_thrown = [line for line in report.get("issues", []) if "JAGE_TESTGAME_HOOK=onstart-throws" in line]
ran_after = [line for line in report.get("issues", []) if "OnUpdate ran after OnStart threw" in line]
assert code == 5 and start_thrown == ["tg-start-throw threw and is stopped: InvalidOperationException: JAGE_TESTGAME_HOOK=onstart-throws"] and not ran_after and report["errors"] >= 1, (code, report.get("issues"))

# a fault: exit 5 at every level, listed once by its fault line, its own Error counted
code, report, result = play("system-throws", "--fail-on", "warning")
thrown = [line for line in report.get("issues", []) if "JAGE_TESTGAME_HOOK=system-throws" in line]
assert code == 5 and thrown == ["tg-throw threw and is stopped: InvalidOperationException: JAGE_TESTGAME_HOOK=system-throws"] and report["errors"] >= 1, (code, report.get("issues"))
with temp_dir("fail-on") as folder:
    copy = pathlib.Path(folder) / "project"
    copy_project(project, copy)
    settings = json.loads((copy / "project.json").read_text(encoding="utf-8"))
    for value, options, expected in (("warning", (), 6), ("loud", (), 3), ("loud", ("--fail-on", "none"), 3)):
        settings["settings"]["player"]["fail_on"] = value
        (copy / "project.json").write_text(json.dumps(settings, indent=2), encoding="utf-8")
        code, report, result = play("missing-clip", *options, folder=str(copy))
        assert code == expected, (value, options, code, result.stderr[-2000:])
    assert "player.fail_on is \"loud\"" in result.stderr, result.stderr[-2000:]
# a camera facing away draws 0 of N instances and emits one warning after ten such frames; facing -Z clears it
with temp_dir("zero-draw") as zfolder:
    zproj = pathlib.Path(zfolder) / "proj"
    subprocess.run([cli, "scene", "project-create", str(zproj), "ZeroDraw"], check=True, capture_output=True, timeout=60)
    subprocess.run([cli, "edit", "csg.combine.create", "--project", str(zproj), "--scene", "main", "name=Box"], check=True, capture_output=True, timeout=60)
    subprocess.run([cli, "edit", "csg.brush.create", "--project", str(zproj), "--scene", "main", "shape=Box"], check=True, capture_output=True, timeout=60)
    subprocess.run([cli, "edit", "csg.bake", "--project", str(zproj), "--scene", "main"], check=True, capture_output=True, timeout=60)
    created = json.loads(subprocess.run([cli, "edit", "entity.create", "--project", str(zproj), "--scene", "main", "name=Cam"], check=True, capture_output=True, text=True, timeout=60).stdout)["created"]
    subprocess.run([cli, "edit", "component.add", "--project", str(zproj), "--scene", "main", f"id={created}", "type=Transform",
                    'value={"position":[0,0,5],"rotation":[0,1,0,0],"scale":[1,1,1]}'], check=True, capture_output=True, timeout=60)
    subprocess.run([cli, "edit", "component.add", "--project", str(zproj), "--scene", "main", f"id={created}", "type=Camera",
                    'value={"main":true,"clear_flags":"SolidColor","clear_color":[0.012,0.012,0.02,1]}'], check=True, capture_output=True, timeout=60)
    zrun = subprocess.run([cli, "play", str(zproj), "--offscreen", "--batch-mode", "--frames", "30", "--fixed-hz", "60", "--size", "160x90", "--json"],
                          capture_output=True, text=True, timeout=90)
    if "no native graphics device" not in zrun.stdout + zrun.stderr:
        assert zrun.returncode == 0, (zrun.returncode, zrun.stderr[-2000:])
        zrep = json.loads(zrun.stdout)
        zero_warns = [line for line in zrep.get("issues", []) if "frame drew 0 of 1 instances" in line]
        assert len(zero_warns) == 1, zrep.get("issues")
        # a few empty frames say nothing: a game may place its camera then
        zshort = subprocess.run([cli, "play", str(zproj), "--offscreen", "--batch-mode", "--frames", "5", "--fixed-hz", "60", "--size", "160x90", "--json"],
                                capture_output=True, text=True, timeout=90)
        assert zshort.returncode == 0 and "frame drew 0 of" not in zshort.stdout + zshort.stderr, (zshort.returncode, zshort.stderr[-2000:])
        zfail = subprocess.run([cli, "play", str(zproj), "--offscreen", "--batch-mode", "--frames", "30", "--fixed-hz", "60", "--size", "160x90", "--fail-on", "warning", "--json"],
                               capture_output=True, text=True, timeout=90)
        assert zfail.returncode == 6, (zfail.returncode, zfail.stderr[-2000:])
        subprocess.run([cli, "edit", "component.add", "--project", str(zproj), "--scene", "main", f"id={created}", "type=Transform",
                        'value={"position":[0,0,5],"rotation":[0,0,0,1],"scale":[1,1,1]}'], check=True, capture_output=True, timeout=60)
        zseen = subprocess.run([cli, "play", str(zproj), "--offscreen", "--batch-mode", "--frames", "30", "--fixed-hz", "60", "--size", "160x90", "--json"],
                               capture_output=True, text=True, timeout=90)
        assert zseen.returncode == 0, (zseen.returncode, zseen.stderr[-2000:])
        zseen_rep = json.loads(zseen.stdout)
        assert not [line for line in zseen_rep.get("issues", []) if "frame drew 0 of" in line], zseen_rep.get("issues")
print(f"fail level: the missing clip is one issue line ({clip[0][:60]}...); exit 0 at none and error, 6 at warning and from project.json, 7 the game's own kept, "
      "2 and 3 for an unknown level (also beside --fail-on), 5 for a fault listed once")
