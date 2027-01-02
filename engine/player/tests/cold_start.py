"""A new game's first and second starts with changed engine shaders. The splash comes at once, the frames make no programs and the
game appears with all of its programs ready (manual 26, "Startup"). With the engine's own files: start_set.py."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from graphics_device import no_device, skip_without_device  # noqa: E402
from test_temp import temp_dir  # noqa: E402

cli = Path(sys.argv[1]).resolve()
HANG_S = 240  # a hang guard, not a measure
WHOLE = "start ahead_programs_made"  # what the start asked for ahead is made too, so its store lacks nothing
TIMED = os.environ.get("JAGE_TIMING_ASSERT", "1") != "0"
FIRST_PICTURE_MS, OWN_FRAME_MS = 500, 1000  # the window's first picture, and a frame of the start less its waits for the card and the recording
LIBRARY = Path(__file__).resolve().parents[2] / "shaders/library"

with temp_dir("player-cold-start") as folder:
    root = Path(folder).resolve()
    home = root / "profile"
    home.mkdir()
    env = dict(os.environ, HOME=str(home), JAGE_USER_CACHE_DIR=str(home / "cache"), JAGE_USER_DATA_DIR=str(home / "data"), JAGE_SHADER_CACHE=str(home / "shaders"),
               XDG_DATA_HOME=str(home), LOCALAPPDATA=str(home), APPDATA=str(home))
    changed = root / "library"  # the text of every shader file is part of its programs' keys
    shutil.copytree(LIBRARY, changed)
    for file in (changed / "renderer").rglob("*.slang"):  # the splash's own stages stay: the first picture waits for no compile
        file.write_bytes(file.read_bytes() + b"\n// changed\n")
    env["JAGE_SHADER_LIBRARY"] = str(changed)
    project, report = root / "Harbour", root / "start.json"

    def run(*args):
        p = subprocess.run([cli, *args], cwd=root, env=env, text=True, capture_output=True, timeout=HANG_S)
        assert p.returncode == 0, ([str(a) for a in args], p.returncode, (p.stdout + p.stderr)[-4000:])

    def start(tag):
        report.unlink(missing_ok=True)
        steps, out, log = (root / f"{tag}.{kind}" for kind in ("steps", "json", "log"))
        steps.write_text("", encoding="utf-8")
        command = [cli, "play", project, "--offscreen", "--splash", "--size", "640x360", "--startup-report", report, "--json", "--log", log]
        settings = dict(env, JAGE_PROGRESS_FILE=str(steps))
        command.append("--no-prewarm" if tag == "slow" else "--prewarm")
        if tag == "slow":
            settings["JAGE_PLAYER_SLOW_PROGRAM_MS"] = "800"
        with open(out, "wb") as said:
            game = subprocess.Popen(command, cwd=root, env=settings, stdout=said, stderr=subprocess.STDOUT)
            try:
                ends = time.monotonic() + HANG_S
                while WHOLE not in steps.read_text(encoding="utf-8", errors="replace"):
                    text = out.read_text(encoding="utf-8", errors="replace")
                    if game.poll() == 3 and no_device(text):
                        skip_without_device("the first start of a new game", text)
                    assert game.poll() is None and time.monotonic() < ends, (tag, game.returncode, text[-4000:])
                    time.sleep(0.05)
                game.terminate()
                code = game.wait(HANG_S)
            finally:
                if game.poll() is None:
                    game.kill()
        out, log = out.read_text(encoding="utf-8"), log.read_text(encoding="utf-8")
        assert code == 0, (tag, code, (out + log)[-4000:])
        played, data = json.loads(out[out.index("{"):]), json.loads(report.read_text(encoding="utf-8"))
        at = {e["name"]: e["ms"] for e in data["events"]}
        hidden, waits, after = data["hidden"], played["load_waits"], data["after_fade"]
        events = [line.partition("\t")[2] for line in steps.read_text(encoding="utf-8", errors="replace").splitlines()]
        compiled = sum(event.startswith("compile ") for event in events)
        release = events.index("start splash_released")
        late = [event for event in events[release:events.index("start play_started")] if event.startswith(("compile ", "shader ", "pipeline ", "compute "))]
        # the new game has no water: neither its start nor its splash makes the water's first surface
        water = [event for event in events[:events.index("start play_started")] if event.startswith("pipeline ") and "JAGE/Water" in event]
        assert not water, (tag, water)
        # ahead of its need a start makes the plain water alone: a stage of the picture comes before play starts
        ahead = [event for event in events[events.index("start play_started"):] if event.startswith("compile ")]
        assert all(event.startswith("compile water.slang ") for event in ahead), (tag, ahead)
        # where the device draws in software it does so with --prewarm alone
        plain = [event for event in events[events.index("start play_started"):] if event.startswith("pipeline ") and "JAGE/Water" in event]
        assert not software or bool(plain) == (tag != "slow"), (tag, plain)
        # with an empty store that is work, and the mark comes behind it
        assert ahead or not tag.startswith("cold"), (tag, events[events.index("start play_started"):])
        assert not [event for event in events[events.index(WHOLE):] if event.startswith("compile ")], (tag, ahead)
        assert data["first_logo_ms"] >= data["first_pixel_ms"], (data["first_logo_ms"], data["first_pixel_ms"])
        print(f"{tag}: first picture {data['first_pixel_ms']:.0f} ms, the first with a logo {data['first_logo_ms']:.0f} ms, ready {at['ready']:.0f} ms, {compiled} shader stages compiled, {len(ahead)} of them ahead in play, longest hidden frame "
              f"{hidden['longest_frame_ms']:.0f} ms, {hidden['programs_made_by_frames']} programs made by frames, {hidden['programs_at_release']} left at the first shown one, {hidden['waited_ms']:.0f} ms between idle hidden frames, "
              f"{waits['count']} waits of {waits['total_ns'] / 1e6:.0f} ms, a picture stood {data['loading']['longest_still_ms']:.0f} ms at \"{data['loading']['longest_still_words']}\"")
        print(f"{tag}: held {hidden['program_held_ms']:.1f} ms for programs, released at frame {hidden['released_frame']}, "
              f"{hidden['built_before_ready']} built before release, {len(late)} program builds started after release, {after['late_objects']} built in the fade or the next second")
        for line in log.splitlines():
            if "of the start stood" in line or "] core: loading held" in line:
                print("   ", line)
        stood = [line for line in log.splitlines() if "on a frame's thread" in line]
        assert hidden["programs_made_by_frames"] == 0, stood[:20]
        assert waits["count"] == 0, waits
        assert at["first_game_frame"] <= at["splash_released"] <= at["ready"] <= at["splash_fade_started"] <= at["play_started"], at
        # the picture waits for no compiler, .NET and the game's assembly are read beside the load, and only idle hidden frames wait
        assert at["first_frame_presented"] < at["code_compiled"] < at["code_read"] < at["game_code_loaded"], at
        assert 0 <= hidden["waited_ms"] <= at["ready"] - at["first_game_frame"], (hidden, at)
        rows = data["stood"]["longest"]
        assert data["stood"]["frames"] == log.count("of the start stood"), (data["stood"]["frames"], log[-4000:])
        assert not [row for row in rows if row["made_itself"] or row["load_waits"]], rows
        own = max((row["ms"] - row["draw_wait_ms"] - row["card_wait_ms"] for row in rows), default=0)
        print(f"{tag}: the longest frame less its waits {own:.0f} ms, at most {OWN_FRAME_MS}; the first picture at most {FIRST_PICTURE_MS} ms; {'asserted' if TIMED else 'reported only'}")
        return compiled, log, data["first_pixel_ms"] < FIRST_PICTURE_MS and own < OWN_FRAME_MS, (tag, hidden, after, late)

    info = subprocess.run([cli, "rhi-info", "--json"], cwd=root, env=env, text=True, capture_output=True, timeout=HANG_S)
    software = '"software":true' in info.stdout.replace(" ", "")
    run("new", "Harbour", "--folder", project)
    run("script", "build", project)
    compiled, log, prompt, cold = start("cold")
    if TIMED and not prompt:  # a machine that held it up: once more, every store empty again
        shutil.rmtree(home)
        home.mkdir()
        compiled, log, prompt, cold = start("cold-again")
    assert compiled > 0, "the store was not empty: nothing was compiled"
    assert prompt or not TIMED, "the first picture or a frame of the first start came too late, twice"
    said = [line for line in log.splitlines() if "compiled on this machine: " in line]
    assert len(said) == 1 and int(said[0].split(" shader")[0].split()[-1]) <= compiled, (compiled, said)
    print("   ", said[0])
    compiled, log, _, warm = start("warm")
    assert compiled == 0 and "compiled on this machine" not in log, (compiled, log[-2000:])
    _, _, _, slow = start("slow")
    for tag, hidden, after, late in (cold, warm, slow):
        assert not hidden["program_hold_timed_out"] and hidden["programs_at_release"] == 0, (tag, hidden, late[:10])
        assert hidden["built_before_ready"] == 0 and hidden["programs_late_ms"] == 0, (tag, hidden)
        assert not late and after["late_objects"] == 0, (tag, late[:10], after["late"][:10])
        if tag == "slow":
            assert hidden["program_held_ms"] > 500, hidden
