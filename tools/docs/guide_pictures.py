#!/usr/bin/env python3
"""Draws the pictures of the guides with an installed engine and its templates, without a window (manual 14, "The documentation portal").
usage: guide_pictures.py <engine> [<picture>...] [--out DIR] [--work DIR] [--disk NAME] [--gate COMMAND]
<engine> is a folder with bin/jage, or JAGE.app or the folder that holds it. A picture is NN/name, NN alone draws a guide's, none all.
Every picture starts from a fresh copy of a template project and an editor that remembers nothing; cuts are never scaled.
Look at every picture afterwards: the cuts are places of the default layout at 1600 x 1000 points."""
import argparse
import collections
import json
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import time
import zlib

ROOT = Path(__file__).resolve().parents[2]
SIZE = (1600, 1000)  # the editor window in points
SCALE = 2  # pixels per point
PROJECTS = {"game": "Glimmer", "coop": "Crew"}  # the template and the name the guides give its project
PICTURES = {}  # "NN/name" -> the picture


class Picture:
    def __init__(self, name, draw, crop, template, true_colour):
        self.name, self.draw, self.crop, self.template, self.true_colour = name, draw, crop, template, true_colour


def picture(name, crop=None, template="game", true_colour=False):
    """Registers a function that draws `name` into Studio; `crop` is x, y, width, height in points.
    `true_colour` keeps all colours, for a picture of mostly 3D view, whose shades 256 colours would show as steps."""
    def register(draw):
        PICTURES[name] = Picture(name, draw, crop, template, true_colour)
        return draw
    return register


# ---- the engine, its projects and one run of it

def find_engine(path):
    root = Path(path).resolve()
    binary = "jage.exe" if os.name == "nt" else "jage"
    for each in (root, root / "JAGE.app/Contents/Resources/engine", root / "Contents/Resources/engine", root / "engine"):
        if (each / "bin" / binary).is_file():
            return each, each / "bin" / binary
    sys.exit(f"no bin/{binary} below {root}")


class Studio:
    """The work folder, the place of the projects and the engine that draws."""

    def __init__(self, engine, work, disk, gate):
        self.engine, self.jage = find_engine(engine)
        self.work = Path(work).resolve()
        self.gate = shlex.split(gate) if gate else []
        for folder in ("home", "tmp", "log", "data", "state", "shots"):
            (self.work / folder).mkdir(parents=True, exist_ok=True)
        self.disk = disk
        self.place = Path("/Volumes") / disk if disk else self.work / "projects"
        self.mounted = False
        self.name = ""

    def __enter__(self):
        if self.disk:
            if sys.platform != "darwin":
                sys.exit("--disk makes a macOS disk image")
            if self.place.exists():
                sys.exit(f"{self.place} is there already: another run, or a drive of yours")
            image = self.work / "projects.sparseimage"
            if not image.is_file():
                subprocess.run(["hdiutil", "create", "-quiet", "-size", "6g", "-type", "SPARSE", "-fs", "APFS", "-volname", self.disk, str(image)], check=True)
            subprocess.run(["hdiutil", "attach", "-quiet", "-nobrowse", "-noautoopen", str(image)], check=True)
            self.mounted = True
        (self.place / "JAGE Projects").mkdir(parents=True, exist_ok=True)
        return self

    def __exit__(self, *_):
        if self.mounted:
            os.chdir(self.work)
            if subprocess.run(["hdiutil", "detach", "-quiet", str(self.place)]).returncode:
                subprocess.run(["hdiutil", "detach", "-quiet", "-force", str(self.place)])

    def env(self, **extra):
        keep = {k: os.environ[k] for k in ("PATH", "LANG", "SYSTEMROOT", "TEMP") if k in os.environ}
        keep.update(HOME=str(self.work / "home"), TMPDIR=str(self.work / "tmp"), JAGE_USER_DATA_DIR=str(self.work / "data" / (self.name or "prepare")),
                    JAGE_EDITOR_STATE=str(self.work / "state" / f"{self.name or 'prepare'}.json"),
                    JAGE_EDITOR_LAYOUTS=str(self.work / "state" / f"{self.name or 'prepare'}-layouts.json"))
        keep.update(extra)
        return keep

    def wait_for_gate(self):
        if self.gate and subprocess.run(self.gate).returncode:
            sys.exit("the gate did not open")

    def command(self, *words, log):
        """One jage command; its output goes to a log, which a failure shows the end of."""
        self.wait_for_gate()
        with open(self.work / "log" / log, "ab") as out:
            done = subprocess.run([str(self.jage), *map(str, words)], env=self.env(), stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT)
        if done.returncode:
            sys.stdout.write((self.work / "log" / log).read_text(encoding="utf-8", errors="replace")[-3000:])
            raise RuntimeError(f"jage {words[0]} ended with {done.returncode}")

    def master(self, template):
        """The project of a template as the button Create project makes it, compiled and with its shaders ready."""
        name = PROJECTS[template]
        folder, ready = self.work / "master" / name, self.work / "master" / f"{name}.ready"
        if not ready.is_file():
            shutil.rmtree(folder, ignore_errors=True)
            folder.parent.mkdir(parents=True, exist_ok=True)
            log = f"prepare-{template}.log"
            self.command("new", name, "--template", template, "--folder", folder, log=log)
            self.command("script", "build", folder, log=log)
            self.command("assets", "derive", folder, "--shaders", log=log)
            ready.touch()
        return folder

    def fresh(self, template):
        """A copy of the template's project at the place the pictures show, and an editor that remembers nothing."""
        master = self.master(template)
        shutil.rmtree(self.work / "data" / self.name, ignore_errors=True)
        for state in (self.work / "state").glob(f"{self.name}*.json"):
            state.unlink()
        project = self.place / "JAGE Projects" / PROJECTS[template]
        shutil.rmtree(project, ignore_errors=True)
        shutil.copytree(master, project, symlinks=True)
        return project

    # ---- a run that counts frames: every command runs before the first of them

    def shot(self, project, runs=(), frames=3000, template="game", home=None, play=False):
        """One editor run of `frames` frames after the commands `runs`, and the picture of its window."""
        out = self.work / "shots" / f"{self.name}.png"
        out.unlink(missing_ok=True)
        if not project:
            (self.work / "state" / f"{self.name}.json").unlink(missing_ok=True)
        words = ["editor"] + ([str(project), "--created-from", template] if project else [])
        words += ["--headless", "--size", f"{SIZE[0]}x{SIZE[1]}", "--scale", str(SCALE), "--log", str(self.work / "log" / f"{self.name}.log"),
                  "--frames", str(frames)] + (["--play"] if play else [])
        for command, args in runs:
            words += ["--run", command, json.dumps(args)]
        words += ["--screenshot", str(out)]
        self.wait_for_gate()
        with open(self.work / "log" / f"{self.name}.out", "wb") as log:
            done = subprocess.run([str(self.jage), *words], env=self.env(**({"HOME": home} if home else {})), stdin=subprocess.DEVNULL, stdout=log,
                                  stderr=subprocess.STDOUT, timeout=1800)
        if done.returncode or not out.is_file():
            sys.stdout.write((self.work / "log" / f"{self.name}.out").read_text(encoding="utf-8", errors="replace")[-3000:])
            raise RuntimeError(f"{self.name}: the editor ended with {done.returncode}")
        return out

    # ---- the game alone, with keys given at frame numbers

    def play(self, project, keys, frames, size):
        """The project played without a window for `frames` frames with the input rows `keys`, and its last frame."""
        out = self.work / "shots" / f"{self.name}.png"
        out.unlink(missing_ok=True)
        rows = self.work / "state" / f"{self.name}-input.json"
        rows.write_text(json.dumps(keys), encoding="utf-8")
        self.command("play", project, "--offscreen", "--size", f"{size[0]}x{size[1]}", "--dpi-scale", SCALE, "--frames", frames, "--fixed-hz", 60,
                     "--no-splash", "--input", rows, "--screenshot", out, log=f"{self.name}.out")
        return out


# ---- objects and files of the project

def scene_object(project, name):
    """(id, components) of the one object of the scene main with this name."""
    found = []

    def walk(value):
        if isinstance(value, dict):
            if value.get("name") == name and "components" in value:
                found.append(value)
            for each in value.values():
                walk(each)
        elif isinstance(value, list):
            for each in value:
                walk(each)

    for file in sorted((Path(project) / "scenes/main/objects").glob("*.json")):
        walk(json.loads(file.read_text(encoding="utf-8")))
    if len(found) != 1:
        raise RuntimeError(f"{len(found)} objects are called {name} in {project}")
    return found[0]["id"], found[0]["components"]


def select(project, name):
    return ("selection.set", {"ids": [scene_object(project, name)[0]]})


def asset_id(project, path):
    entries = json.loads((Path(project) / "assets.manifest.json").read_text(encoding="utf-8"))["entries"]
    return next(e["id"] for e in entries if e["path"] == path)


def code_block(guide, marker):
    """The one fenced block of a guide that holds `marker`: a picture shows what the guide tells a reader to write."""
    text = (ROOT / "docs/guides" / f"{guide}.md").read_text(encoding="utf-8")
    found = [block.split("\n", 1)[1] for block in text.split("\n```")[1::2] if marker in block]
    if len(found) != 1:
        raise RuntimeError(f"{len(found)} blocks of {guide} hold {marker}")
    return found[0].rstrip("\n") + "\n"


def insert_after(file, marker, text):
    lines = file.read_text(encoding="utf-8").split("\n")
    at = next(i for i, line in enumerate(lines) if marker in line)
    lines.insert(at + 1, text.rstrip("\n"))
    file.write_text("\n".join(lines), encoding="utf-8")


# ---- cut and encode

def png_rows(file, last):
    """(width, height, bytes per pixel, the first `last` rows) of an 8 bit RGB or RGBA PNG without interlace."""
    data = Path(file).read_bytes()
    at, head, body = 8, None, []
    while at < len(data):
        size, kind = struct.unpack(">I4s", data[at:at + 8])
        if kind == b"IHDR":
            head = struct.unpack(">IIBBBBB", data[at + 8:at + 8 + size])
        elif kind == b"IDAT":
            body.append(data[at + 8:at + 8 + size])
        at += 12 + size
    width, height, depth, colour, _, _, lace = head
    if depth != 8 or colour not in (2, 6) or lace:
        raise RuntimeError(f"{file}: not an 8 bit RGB or RGBA PNG")
    n = 3 if colour == 2 else 4
    raw, stride, rows, before = zlib.decompress(b"".join(body)), width * n, [], bytes(width * n)
    for y in range(min(height, last)):
        at = y * (stride + 1)
        kind, line = raw[at], bytearray(raw[at + 1:at + 1 + stride])
        if kind == 1:
            for i in range(n, stride):
                line[i] = (line[i] + line[i - n]) & 255
        elif kind == 2:
            line = bytearray((a + b) & 255 for a, b in zip(line, before))
        elif kind == 3:
            for i in range(stride):
                line[i] = (line[i] + (((line[i - n] if i >= n else 0) + before[i]) >> 1)) & 255
        elif kind == 4:
            for i in range(stride):
                a, b, c = (line[i - n] if i >= n else 0), before[i], (before[i - n] if i >= n else 0)
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        before = bytes(line)
        rows.append(before)
    return width, height, n, rows


def palette_of(counts, most=256, rounds=3):
    """At most `most` colours: boxes split where the squared error is largest, then moved to their own means; a flat area keeps its colour."""
    def measure(box):
        total = sum(n for _, n in box)
        errors = []
        for c in range(3):
            mean = sum(k[c] * n for k, n in box) / total
            errors.append(sum((k[c] - mean) ** 2 * n for k, n in box))
        return (sum(errors) if len(box) > 1 else -1.0), errors.index(max(errors)), total, box

    def middle(box, total):
        top, n = max(box, key=lambda item: item[1])
        return tuple(top) if n * 2 > total else tuple(round(sum(k[c] * m for k, m in box) / total) for c in range(3))

    boxes = [measure(list(counts.items()))]
    while len(boxes) < min(most, len(counts)):
        at = max(range(len(boxes)), key=lambda i: boxes[i][0])
        _, channel, total, box = boxes[at]
        box.sort(key=lambda item: item[0][channel])
        run, cut_at = 0, 1
        for cut_at, (_, n) in enumerate(box, 1):
            run += n
            if run * 2 >= total:
                break
        cut_at = min(max(cut_at, 1), len(box) - 1)
        boxes[at] = measure(box[:cut_at])
        boxes.append(measure(box[cut_at:]))
    colours = [middle(box, total) for _, _, total, box in boxes]
    for round_ in range(rounds + 1):
        parts = [(c[0], c[1], c[2], i) for i, c in enumerate(colours)]
        index = {k: min(((k[0] - r) ** 2 + (k[1] - g) ** 2 + (k[2] - b) ** 2, i) for r, g, b, i in parts)[1] for k in counts}
        if round_ == rounds:
            return colours, index
        members = [[] for _ in colours]
        for k, n in counts.items():
            members[index[k]].append((k, n))
        colours = [middle(box, sum(n for _, n in box)) if box else colours[i] for i, box in enumerate(members)]


def png(file, width, height, colour, body, palette=b""):
    """A PNG that holds its pixels and nothing else."""
    def chunk(kind, part):
        return struct.pack(">I", len(part)) + kind + part + struct.pack(">I", zlib.crc32(kind + part))

    head = struct.pack(">IIBBBBB", width, height, 8, colour, 0, 0, 0)
    Path(file).write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", head) + (chunk(b"PLTE", palette) if palette else b"")
                           + chunk(b"IDAT", zlib.compress(body, 9)) + chunk(b"IEND", b""))


def write_png(file, rows, true_colour=False):
    """RGB rows as a PNG of 256 colours, in which text stays as sharp as it was drawn, or of all colours."""
    if true_colour:
        weight = bytes(min(v, 256 - v) for v in range(256))
        before, out = bytes(len(rows[0])), []
        for row in rows:
            sub = bytes((a - b) & 255 for a, b in zip(row, bytes(3) + row[:-3]))
            up = bytes((a - b) & 255 for a, b in zip(row, before))
            best = min(((0, row), (1, sub), (2, up)), key=lambda f: sum(f[1].translate(weight)))
            out.append(bytes((best[0],)) + best[1])
            before = row
        png(file, len(rows[0]) // 3, len(rows), 2, b"".join(out))
        return
    counts, smooth = collections.Counter(), collections.Counter()
    for row in rows:
        pixels = [row[i:i + 3] for i in range(0, len(row), 3)]
        counts.update(pixels)
        # a pixel between two near ones lies in a gradient, where a step shows most
        smooth.update(b for a, b, c in zip(pixels, pixels[1:], pixels[2:]) if abs(a[1] - b[1]) < 4 and abs(c[1] - b[1]) < 4)
    colours, index = palette_of({k: n + 15 * smooth[k] for k, n in counts.items()})
    body = b"".join(b"\0" + bytes(index[row[i:i + 3]] for i in range(0, len(row), 3)) for row in rows)
    png(file, len(rows[0]) // 3, len(rows), 3, body, bytes(v for colour in colours for v in colour))


def cut(shot, crop, target, true_colour=False):
    """The part `crop` (points) of the window's picture as `target`; the pixels are never scaled."""
    x, y, w, h = [v * SCALE for v in crop] if crop else (0, 0, 0, 0)
    width, height, n, rows = png_rows(shot, y + h if crop else 10 ** 9)
    if not crop:
        w, h = width, height
    if x + w > width or y + h > height:
        raise RuntimeError(f"{target.name}: the cut leaves the window")
    part = []
    for row in rows[y:y + h]:
        pixels = bytearray(row[x * n:(x + w) * n])
        if n == 4:
            del pixels[3::4]
        part.append(bytes(pixels))
    target.parent.mkdir(parents=True, exist_ok=True)
    write_png(target, part, true_colour)


# ---- guide 01, "Your first 3D game"

INSPECTOR = (1248, 52, 352)  # left, top and width of the Inspector in the default layout


def inspector(height):
    return (*INSPECTOR, height)


def fold(*types):
    return [("inspector.fold", {"type": each, "folded": True}) for each in types]


def presets():
    """A preset of the Game tab's size under the name Free and a space: a headless editor knows the tab's size too late for Free itself."""
    return [("game.preset.add", {"name": "Free ", "kind": "resolution", "width": 935 * SCALE, "height": 1065 * SCALE // 2, "dpi_scale": SCALE}),
            ("game.configure", {"preset": "Free "})]


# its home folder does not exist, so the start view offers its folder and writes nothing
@picture("01/new-project", crop=(260, 60, 860, 640), template=None)
def new_project(studio, _):
    return studio.shot(None, home="/Users/alex" if sys.platform == "darwin" else "/home/alex")


@picture("01/editor")
def editor(studio, project):
    return studio.shot(project)


@picture("01/cube-selected", crop=(0, 52, 1600, 627))
def cube_selected(studio, project):
    return studio.shot(project, [select(project, "Cube")])


@picture("01/cube-position", crop=inspector(206))
def cube_position(studio, project):
    cube, components = scene_object(project, "Cube")
    position = list(components["Transform"]["position"])
    position[1] = 1.5
    return studio.shot(project, [select(project, "Cube"), ("property.set", {"id": cube, "type": "Transform", "field": "position", "value": position})])


@picture("01/create-menu", crop=(0, 0, 560, 720))
def create_menu(studio, project):
    return studio.shot(project, [("window.menu", {"menu": "Entity/Create"})])


@picture("01/lamp", crop=(0, 52, 1600, 627), true_colour=True)
def lamp(studio, project):
    return studio.shot(project, [("view.camera", {"x": 0.8, "y": 2.6, "z": 7.2, "yaw": 0.04, "pitch": -0.22}),
                                 ("object.create", {"kind": "point-light", "id": "lampaa"}), ("entity.rename", {"id": "lampaa", "name": "Lamp"}),
                                 ("property.set", {"id": "lampaa", "type": "Transform", "field": "position", "value": [2, 2, 2]})])


@picture("01/toolbar", crop=(700, 24, 200, 31))
def toolbar(studio, project):
    return studio.shot(project)


@picture("01/game", crop=(298, 24, 950, 618), true_colour=True)
def game(studio, project):
    return studio.shot(project, presets(), frames=300, play=True)


# the panel shows the end of a build that ran while it was open: the first build is made ahead, so the picture's own one is short
@picture("01/build", crop=(1196, 52, 404, 194))
def build(studio, project):
    platform = {"darwin": "macos", "win32": "windows"}.get(sys.platform, "linux")
    studio.command("build", project, "--platform", platform, "--out", project / "builds" / platform, log="first-build.log")
    return studio.shot(project, [("window.show", {"panel": "build"}), ("build.run", {"platform": platform})], frames=1000000)


# ---- guide 03, "Write gameplay in C#"

PROJECT_PANEL = (0, 683, 1245)  # left, top and width of the Project panel in the default layout


@picture("03/project-panel", crop=(*PROJECT_PANEL, 261))
def project_panel(studio, project):
    return studio.shot(project)


@picture("03/code-editor", crop=(0, 0, 400, 520))
def code_editor(studio, project):
    return studio.shot(project, [("window.menu", {"menu": "Edit/Code Editor"})])


@picture("03/component", crop=inspector(410))
def component(studio, project):
    (project / "source/Bob.cs").write_text(code_block("03-csharp-scripting", "class BobSystem"), encoding="utf-8")
    studio.command("script", "build", project, log=f"{studio.name}-script.log")
    cube = scene_object(project, "Cube")[0]
    return studio.shot(project, [select(project, "Cube"), ("component.add", {"id": cube, "type": "Bob"})] + fold("Transform", "Spinner", "CsgCombine", "Collider"))


# ---- guide 04, "Build a UI and a HUD"

@picture("04/hud-component", crop=inspector(556))
def hud_component(studio, project):
    return studio.shot(project, [("window.show", {"panel": "game"}), select(project, "Hud")] + presets())


@picture("04/hud-files", crop=(*PROJECT_PANEL, 284))
def hud_files(studio, project):
    return studio.shot(project, [("asset.show", {"id": asset_id(project, "ui/hud.xml")})])


@picture("04/score", crop=(581, 82, 667, 170), true_colour=True)
def score(studio, project):
    insert_after(project / "assets/ui/hud.xml", 'name="title"', "    " + code_block("04-ui-and-hud", 'class="score" text="SCORE 0"/>'))
    with open(project / "assets/ui/hud.uss", "a", encoding="utf-8") as sheet:
        sheet.write(code_block("04-ui-and-hud", ".score {"))
    return studio.shot(project, [("window.show", {"panel": "game"})] + presets(), frames=600)


@picture("04/pause", crop=inspector(556))
def pause(studio, project):
    return studio.shot(project, [("ui.new", {"name": "Pause", "id": "pauseb"}),
                                 ("property.set", {"id": "pauseb", "type": "UiDocument", "field": "sort_order", "value": 10})])


@picture("04/localisation", crop=(1196, 52, 404, 420))
def localisation(studio, project):
    tables = project / "localization"
    studio.command("loc", "create", tables, "en", log=f"{studio.name}-loc.log")
    studio.command("loc", "add-language", tables, "de", "German", log=f"{studio.name}-loc.log")
    studio.command("loc", "set", tables, "hud.hint", "en", "WASD MOVE \u00b7 SPACE JUMP \u00b7 B BOOST \u00b7 V FLY \u00b7 F1 CREDITS", log=f"{studio.name}-loc.log")
    studio.command("loc", "set", tables, "hud.hint", "de", "WASD LAUFEN \u00b7 LEERTASTE SPRINGEN \u00b7 B TEMPO \u00b7 V FLIEGEN \u00b7 F1 CREDITS",
                   log=f"{studio.name}-loc.log")
    return studio.shot(project, [("window.show", {"panel": "localisation"})])


# ---- guide 06, "Physics, audio and shipping"

@picture("06/ground", crop=inspector(572))
def ground(studio, project):
    return studio.shot(project, [select(project, "Ground")] + fold("Transform"))


@picture("06/crate", crop=inspector(342))
def crate(studio, project):
    cube = scene_object(project, "Cube")[0]
    return studio.shot(project, [("entity.duplicate", {"id": cube, "new_id": "crateb"}), ("entity.rename", {"id": "crateb", "name": "Crate"}),
                                 ("property.set", {"id": "crateb", "type": "Transform", "field": "position", "value": [3, 5, 0]}),
                                 ("selection.set", {"ids": ["crateb"]})] + fold("Collider", "CsgCombine"))


@picture("06/camera-rig", crop=inspector(690))
def camera_rig(studio, project):
    return studio.shot(project, [select(project, "Follow")] + fold("Transform", "CameraBlend", "CameraDeoccluder", "CameraState", "FreeCamera", "VirtualCamera"))


@picture("06/audio-source", crop=inspector(830))
def audio_source(studio, project):
    cube = scene_object(project, "Cube")[0]
    return studio.shot(project, [select(project, "Cube"), ("component.add", {"id": cube, "type": "AudioSource"})]
                       + fold("Transform", "Spinner", "CsgCombine", "Collider"))


# the first command starts the audio engine, which only then takes the buses as they are defined
@picture("06/audio-panel", crop=(1196, 52, 404, 445))
def audio_panel(studio, project):
    return studio.shot(project, [("audio.bus.set", {}), ("audio.bus.define", {"bus": "music"}), ("audio.bus.define", {"bus": "sfx"}),
                                 ("window.show", {"panel": "audio"})])


@picture("06/build-panel", crop=(1196, 52, 404, 120))
def build_panel(studio, project):
    return studio.shot(project, [("window.show", {"panel": "build"})])


# ---- guide 08, "Make a four-player co-op game on Steam"

@picture("08/lobby", crop=(478, 200, 324, 322), template="coop")
def lobby(studio, project):
    return studio.play(project, [{"frame": 60, "key": "Enter"}], 150, (1280, 720))


# ---- the run

def chosen(words):
    if not words:
        return list(PICTURES.values())
    found = []
    for word in words:
        of = [p for name, p in PICTURES.items() if name == word or name.split("/")[0] == word]
        if not of:
            sys.exit(f"no picture {word}; there are {', '.join(PICTURES)}")
        found += of
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("engine")
    parser.add_argument("pictures", nargs="*")
    parser.add_argument("--out", type=Path, default=ROOT / "docs/guides/pictures")
    parser.add_argument("--work", type=Path, default=ROOT / "build/guide-pictures", help="projects, logs and whole windows")
    parser.add_argument("--disk", default="Games" if sys.platform == "darwin" else "",
                        help="macOS: the projects lie on a disk image of this name, so pictures show /Volumes/<name>; empty: below --work")
    parser.add_argument("--gate", default="", help="a command that returns once the machine is free, run before each start of the engine")
    args = parser.parse_args()
    wanted, failed = chosen(args.pictures), []
    with Studio(args.engine, args.work, args.disk, args.gate) as studio:
        for each in wanted:
            guide, name = each.name.split("/")
            target = args.out.resolve() / guide / f"{name}.png"
            studio.name = f"{guide}-{name}"
            print(time.strftime("%H:%M:%S"), each.name, flush=True)
            try:
                project = studio.fresh(each.template) if each.template else None
                cut(each.draw(studio, project), each.crop, target, each.true_colour)
                print(f"  {target.stat().st_size} bytes", flush=True)
            except (OSError, RuntimeError, subprocess.SubprocessError, ValueError) as error:
                failed.append(each.name)
                print(f"  {error}", flush=True)
    if failed:
        sys.exit("not drawn: " + ", ".join(failed))


if __name__ == "__main__":
    main()
