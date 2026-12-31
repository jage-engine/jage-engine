"""Run the optional project's menus through each input device on the player clock."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/ci"))
from test_temp import temp_dir  # noqa: E402

cli = Path(sys.argv[1]).resolve()
music = "audio.volume.music"


def run(*args):
    result = subprocess.run([cli, *args], cwd=root, env=env, text=True, capture_output=True, timeout=120)
    assert result.returncode == 0, (args, result.returncode, result.stdout, result.stderr)
    return result.stdout


def volume():
    return json.loads(run("settings", "get", music, "--project", project, "--json"))["value"]


def point(screen, name, fraction):
    x, y, w, h = controls[screen, name]
    return [int(x + w * fraction), int(y + h / 2)]


def walk(device):
    steps, checks = [], []
    frame = 3
    pointer = device in ("mouse", "touch")

    def snapshot(label, screen, focus=""):
        nonlocal frame
        path = root / (device + "-" + label)
        steps.append(dict(frame=frame, menu=str(path) + ".json"))
        if device == "keyboard":
            steps.append(dict(frame=frame, ui=str(path) + ".txt"))
        checks.append((label, str(path), screen, focus))
        frame += 1

    def press(key, button, target="", fraction=0.5):
        nonlocal frame
        if device == "keyboard":
            steps.append(dict(frame=frame, key=key))
        elif device == "gamepad":
            steps.append(dict(frame=frame, gamepad=dict(id=0, frames=1, buttons=[button])))
        else:
            screen = checks[-1][2]
            position = point(screen, target, fraction)
            if device == "mouse":
                steps.append(dict(frame=frame, click=position))
            else:
                finger = dict(id=1, position=position)
                steps.extend([dict(frame=frame, press=finger), dict(frame=frame + 1, release=finger)])
        frame += 4

    def move(direction):
        if not pointer:
            press(direction + " Arrow", "Dpad" + direction)

    def choose(target):
        press("Enter", "South", target)

    def pause():
        press("Escape", "Start", "open-pause")

    snapshot("start", "main", "play")
    move("Down")
    if not pointer:
        snapshot("down", "main", "options")
        move("Right")
        snapshot("right", "main", "quit")
        move("Left")
        snapshot("left", "main", "options")
    choose("options")
    snapshot("options", "jage.settings", "tab.audio")
    if not pointer:
        move("Down")
        snapshot("master", "jage.settings", "audio.volume.master")
        move("Down")
        snapshot("volume", "jage.settings", music)
    press("Left Arrow", "DpadLeft", music, 0.4)
    snapshot("edit", "jage.settings", music)
    press("Escape", "East", "back")
    snapshot("back", "main", "options")
    move("Up")
    snapshot("up", "main", "play")
    choose("play")
    snapshot("play", "")
    pause()
    snapshot("pause", "pause", "resume")
    choose("resume")
    snapshot("resume", "")
    pause()
    snapshot("pause-quit", "pause", "resume")
    move("Down")
    move("Right")
    choose("quit")
    snapshot("confirm", "jage.dialog", "answer-1")
    move("Down")
    quit_frame = frame
    choose("answer-0")

    script = root / "input.json"
    script.write_text(json.dumps(steps), encoding="utf-8")
    report = json.loads(run("play", project, "--headless", "--frames", str(frame + 20), "--fixed-hz", "60",
                            "--size", "960x600", "--input", script, "--fail-on", "error", "--json"))
    for label, path, screen, focus in checks:
        stack = json.loads(Path(path + ".json").read_text(encoding="utf-8"))
        top = stack[-1] if stack else {}
        assert top.get("id", "") == screen, (device, label, stack)
        if screen:
            assert top["visible"] and (pointer or top["focus"] == focus), (device, label, stack)
        if screen == "pause":
            assert top["paused"], (device, label, stack)
        if device == "keyboard":
            ui = Path(path + ".txt").read_text(encoding="utf-8")
            if label in ("play", "resume"):
                notice = next(line for line in ui.splitlines() if "#notice-0" in line)
                assert '"Ready"' in notice or '"Bereit"' in notice, notice
                angle = next(line for line in ui.splitlines() if "#angle." in line)
                top = float(notice.split("[", 1)[1].split()[1])
                _, y, panel_width, h = map(float, angle.split("[", 1)[1].split("]", 1)[0].split())
                assert top >= (y + h) * 960 / panel_width, (angle, notice)
            for name in ("play", "options", "quit", music, "back", "open-pause", "resume", "answer-0"):
                match = re.search(r"#" + re.escape(name) + r"(?:\.[\w-]+)* \[([^\]]+)\]", ui)
                if match:
                    controls[screen, name] = tuple(map(float, match[1].split()))
    # The report counts completed frames. Submit can quit before its own frame completes.
    assert quit_frame - 1 <= report["frames"] <= quit_frame + 2, (device, report["frames"], quit_frame)
    saved = volume()
    assert 0 < saved < 100 and (pointer or saved == 95), (device, saved)
    print(f"{device}: {len(checks)} states, quit after {report['frames']} frames, music {saved}%")
    return saved


with temp_dir("player-menu") as folder:
    root = Path(folder).resolve()
    home = root / "profile"
    home.mkdir()
    env = dict(os.environ, HOME=str(home), JAGE_USER_CACHE_DIR=str(home / "cache"),
               JAGE_USER_DATA_DIR=str(home / "data"), XDG_DATA_HOME=str(home), LOCALAPPDATA=str(home), APPDATA=str(home))
    project = root / "MenuGame"
    run("new", "MenuGame", "--framework", "--folder", project)
    for locale in ("en", "de"):
        run("menu", "validate", "--project", project, "--locale", locale)
    run("script", "build", project)
    controls = {}
    for device in ("keyboard", "gamepad", "mouse", "touch"):
        run("settings", "reset", music, "--project", project)
        assert volume() == 100
        value = walk(device)
        restart = root / "restart.json"
        ui = root / (device + "-restored.txt")
        restart.write_text(json.dumps([dict(frame=3, key="Down Arrow"), dict(frame=6, key="Enter"),
                                       dict(frame=10, ui=str(ui))]), encoding="utf-8")
        run("play", project, "--headless", "--frames", "12", "--fixed-hz", "60", "--input", restart, "--fail-on", "error")
        label = next(line for line in ui.read_text(encoding="utf-8").splitlines() if "#value." + music in line)
        assert f'"{value:g}%"' in label, (device, label)

    # two fingers: one drags the slider while the other rests on the page and is lifted first
    run("settings", "reset", music, "--project", project)
    from_x, y = point("jage.settings", music, 0.9)
    to_x = point("jage.settings", music, 0.3)[0]
    x, top = point("main", "options", 0.5)
    fingers = root / "fingers.json"
    fingers.write_text(json.dumps([
        dict(frame=8, press=dict(id=1, position=[x, top])), dict(frame=9, release=dict(id=1, position=[x, top])),
        dict(frame=15, press=dict(id=2, position=[4, 4])), dict(frame=16, press=dict(id=1, position=[from_x, y])),
        dict(frame=17, drag=dict(id=1, frames=6, **{"from": [from_x, y]}, to=[to_x, y])),
        dict(frame=20, release=dict(id=2, position=[4, 4])), dict(frame=25, release=dict(id=1, position=[to_x, y])),
        dict(frame=27, press=dict(id=1, position=point("jage.settings", "back", 0.5))),
        dict(frame=28, release=dict(id=1, position=point("jage.settings", "back", 0.5)))]), encoding="utf-8")
    run("play", project, "--headless", "--frames", "36", "--fixed-hz", "60", "--size", "960x600", "--input", fingers, "--fail-on", "error")
    dragged = volume()
    assert 15 <= dragged <= 45, dragged
    # a row that names nothing says where the rows are
    fingers.write_text(json.dumps([dict(frame=3, finger=[1, 2])]), encoding="utf-8")
    refused = subprocess.run([cli, "play", project, "--headless", "--frames", "4", "--input", fingers], cwd=root, env=env, text=True, capture_output=True, timeout=120)
    assert refused.returncode != 0 and "a finger's press, drag and release" in refused.stdout + refused.stderr, refused

    for template in ("2d", "empty"):
        other = root / template
        run("new", "PocketGame", "--framework", "--template", template, "--folder", other)
        run("script", "build", other)
        start = root / (template + "-start.json")
        stack = root / (template + "-stack.json")
        overlay = root / (template + "-hud.txt")
        start.write_text(json.dumps([dict(frame=3, menu=str(stack)), dict(frame=5, key="Enter"),
                                     dict(frame=9, ui=str(overlay))]), encoding="utf-8")
        run("play", other, "--headless", "--frames", "11", "--fixed-hz", "60", "--size", "390x844",
            "--input", start, "--fail-on", "error")
        top = json.loads(stack.read_text(encoding="utf-8"))[-1]
        assert top["id"] == "main" and top["focus"] == "play", (template, top)
        assert "#notice-0" in overlay.read_text(encoding="utf-8"), template
