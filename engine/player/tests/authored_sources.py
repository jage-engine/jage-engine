"""A scene authored through jage edit: an AudioSource and a ParticleEmitter start by play_on_awake alone and stay quiet without it,
in jage play, and the source in the built player, which has no particle report (manual 11, "Scene load and the wake of a component")."""
import json
import math
import os
import pathlib
import shutil
import signal
import struct
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from graphics_device import device_declared  # noqa: E402
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402

cli, template = sys.argv[1:3]
layout, exe = (sys.argv[3], sys.argv[4]) if len(sys.argv) > 4 and sys.argv[3] else ("", "")
RUN = ["--offscreen", "--frames", "30", "--fixed-hz", "60", "--audio-device", "offline"]
# without a graphics device: headless, and an awake source's run ends once the capture is loud (the clip is made on a worker)
HEADLESS = ["--headless", "--audio-device", "offline"]
LOUD_DEADLINE = 120  # seconds: a hang deadline, the run ends at the first loud block
devices = {"missing": False}


def edit(project, *args):
    r = subprocess.run([cli, "edit", *args, "--project", str(project), "--scene", "Main"], capture_output=True, text=True, timeout=120)
    assert r.returncode == 0, f"jage edit {' '.join(args)}: {r.stdout} {r.stderr}"
    return r.stdout


def peak(wav):
    data = wav.read_bytes()[44:] if wav.exists() else b""
    return max((abs(s) for s in struct.unpack(f"<{len(data) // 2}h", data[:len(data) // 2 * 2])), default=0)


def no_device(r):
    missing = r.returncode == 3 and "no native graphics device" in r.stdout + r.stderr
    assert not (missing and device_declared()), f"a graphics device is declared on this machine and none was made: {r.stdout} {r.stderr}"
    return missing


def until_loud(args, wav, awake):
    """A headless run: an awake source's ends at its capture's first loud block, a quiet one after 30 frames; its output."""
    if not awake:
        return subprocess.run([*args, "--frames", "30"], capture_output=True, text=True, timeout=300)
    p = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        deadline = time.monotonic() + LOUD_DEADLINE
        while p.poll() is None and time.monotonic() < deadline and peak(wav) <= 1000:
            time.sleep(0.02)
        if p.poll() is None:
            p.send_signal(signal.SIGTERM)
        out, err = p.communicate(timeout=120)
    finally:
        # on every exit the run has ended before its folder goes
        if p.poll() is None:
            p.kill()
            p.communicate()
    return subprocess.CompletedProcess(args, p.returncode, out, err)


def run(command, wav, awake):
    r = subprocess.run([*command, *RUN, "--json", "--audio-capture", str(wav)], capture_output=True, text=True, timeout=300)
    if no_device(r):
        devices["missing"] = True
        # the counters from 30 frames of a fixed step, which no worker's pace changes; the sound from a run that ends on it
        r = subprocess.run([*command, *HEADLESS, "--fixed-hz", "60", "--frames", "30", "--json"], capture_output=True, text=True, timeout=300)
        sound = until_loud([*command, *HEADLESS, "--json", "--audio-capture", str(wav)], wav, awake)
        assert sound.returncode == 0, f"{' '.join(command)}: the sound run exits {sound.returncode}: {sound.stdout} {sound.stderr}"
    assert "{" in r.stdout, f"{' '.join(command)}: no report: {r.stdout} {r.stderr}"
    report = json.loads(r.stdout[r.stdout.index("{"):])
    return report, peak(wav)


def run_built(exe, wav, startup, awake):
    # the built player has no --json: its exit code, its startup report's audio device and the captured sound
    r = subprocess.run([exe, *RUN, "--audio-capture", str(wav), "--startup-report", str(startup)], capture_output=True, text=True, timeout=300)
    if no_device(r):
        devices["missing"] = True
        r = until_loud([exe, *HEADLESS, "--audio-capture", str(wav), "--startup-report", str(startup)], wav, awake)
    assert r.returncode == 0, f"{exe}: exit {r.returncode}: {r.stdout} {r.stderr}"
    return json.loads(startup.read_text(encoding="utf-8")), peak(wav)


def check(where, report, loudest, awake):
    sources = report.get("audio_sources", {})
    particles = report["vfx"]["particles_peak"]
    print(f"{where}, play_on_awake {awake}: exit {report['exit_code']}, audio peak {loudest}, particles {particles}, sources {json.dumps(sources)}")
    assert report["exit_code"] == 0
    if awake:
        assert loudest > 1000 and particles > 0 and sources.get("started") == 1, where
    else:
        assert loudest == 0 and particles == 0 and sources.get("started") == 0 and sources.get("never_started") == 1, where


with temp_dir("authored-sources") as tmp:
    tmp = pathlib.Path(tmp)
    project = tmp / "authored"
    shutil.copytree(pathlib.Path(template) / "scenes", project / "scenes")
    shutil.copy(pathlib.Path(template) / "project.json", project / "project.json")
    (project / "assets").mkdir()
    frames = b"".join(struct.pack("<h", int(8000 * math.sin(i * 0.06))) for i in range(48000))
    header = b"RIFF" + struct.pack("<I", 36 + len(frames)) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, 48000, 96000, 2, 16) + b"data" + struct.pack("<I", len(frames))
    (project / "assets" / "tone.wav").write_bytes(header + frames)
    (project / "assets.manifest.json").write_text(json.dumps({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "tone.wav", "licence": "proprietary", "settings": {}}]}))
    music = json.loads(edit(project, "entity.create", "name=Music"))["created"]
    edit(project, "component.add", f"id={music}", "type=AudioSource", 'value={"clip": "00000000000000a1", "loop": true, "spatial_blend": 0, "play_on_awake": true}')
    sparks = json.loads(edit(project, "entity.create", "name=Sparks"))["created"]
    edit(project, "component.add", f"id={sparks}", "type=ParticleEmitter", 'value={"play_on_awake": true, "loop": true}')
    for awake in (True, False):
        if not awake:
            edit(project, "property.set", f"id={music}", "type=AudioSource", "field=play_on_awake", "value=false")
            edit(project, "property.set", f"id={sparks}", "type=ParticleEmitter", "field=play_on_awake", "value=false")
        report, loudest = run([cli, "play", str(project)], tmp / f"play-{awake}.wav", awake)
        check("jage play", report, loudest, awake)
        if layout:
            built = tmp / f"built-{awake}"
            copy_project(layout, built, layout=True)
            shutil.rmtree(built / "content")
            copy_project(project, built / "content", with_cache=True)
            startup, loudest = run_built(str(built / exe), tmp / f"built-{awake}.wav", tmp / f"built-{awake}.json", awake)
            print(f"built player, play_on_awake {awake}: audio {startup.get('audio')}, audio peak {loudest}")
            assert startup.get("audio") == "offline" and (loudest > 1000 if awake else loudest == 0), "built player"
if devices["missing"]:
    print("no graphics device: the runs were headless, the offscreen frames are not checked")
print("ok")
