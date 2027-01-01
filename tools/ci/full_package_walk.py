#!/usr/bin/env python3
"""The engine's full package alone (manual 01, "Unpacked by hand" and "The engine as one zip"): one file, no feed, no network.
Unpacks the archive or the zip with the tool a person of this system has, into a folder with a space and an umlaut in its path, starts the zip's application without
a project, and with that engine makes, compiles, tests, plays, edits and builds the first-game template with a Japanese face, plays the build,
builds and starts its server, and makes and starts a release build of a fresh project, whose private key may lie in its own file alone. JAGE.app must carry a seal that verifies as it was unpacked, because only an application's signature proves the engine in it.
The home is empty, no feed is configured, no .NET is on the PATH and JAGE_ENGINE_PARTS=ask lets no command fetch a part, so a file the package lacks fails the step
that needs it. On macOS the steps run in a sandbox without a network besides this machine and without a write into the engine's folder, as in an app of a
write-protected place; elsewhere the proxies name a closed port. No step may add, change or remove a file of the engine. A caller's JAGE_SHADER_CACHE is kept, so its
next build of a game compiles no shader again. The engine verifies against its signed manifest before and after, and the home of installed engines is still empty at the end.
--version <v>: the engine says it is that version. --device-table <device>: on a machine whose graphics device the engine does not draw with the walk goes on
without a picture and says at its end what it left out; a game's shaders are compiled there as that device asks for them (manual 08, "Device tables"), and no game is built.
--engine-only: the application starts, the engine verifies and has every part; no project and no game is made.
Usage: full_package_walk.py [--version <v>] [--device-table <device>] [--engine-only] <engine archive, zip or tar.xz> [<folder for its work>]. Exit 1 with the step that failed."""
import argparse
import base64
import contextlib
import hashlib
import json
import os
import pathlib
import shutil
import stat
import subprocess
import sys
import tarfile
import time
import zipfile
import zlib

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from built_game import built_game  # noqa: E402
import test_temp  # noqa: E402
import unpack_zip  # noqa: E402

SANDBOX = '(version 1)(allow default)(deny network-outbound (remote ip "*:*"))(allow network-outbound (remote ip "localhost:*"))(deny file-write* (subpath "%s"))'
CLOSED = "http://127.0.0.1:9"
# the probes whose test data only a build tree holds (manual 04, "jage test-scene")
SKIPPED_PROBES = ["rendergraph/test-graph", "rhi/reference-set", "scripting/cpp-module-reload", "scripting/csharp-parity-reload", "weather/world-stage"]
EXE = ".exe" if os.name == "nt" else ""
MACOS = sys.platform == "darwin"


def fail(text):
    print(f"full package: {text}", file=sys.stderr)
    sys.exit(1)


def unpack_here(archive, folder):
    """What unzip does, for an image without it: the files with their modes and links."""
    with zipfile.ZipFile(archive) as z:
        for info in z.infolist():
            mode, target = info.external_attr >> 16, folder / info.filename
            if stat.S_ISLNK(mode):
                target.parent.mkdir(parents=True, exist_ok=True)
                target.symlink_to(z.read(info).decode())
            else:
                z.extract(info, folder)
                if mode and not info.is_dir():
                    target.chmod(stat.S_IMODE(mode))


def unpack(archive, folder):
    folder.mkdir()
    if archive.name.endswith(".tar.xz"):
        with tarfile.open(archive, "r:xz") as tar:
            tar.extractall(folder, filter="data")
            links = sum(member.issym() for member in tar)
        if sorted(p.name for p in folder.iterdir()) != ["JAGE"] or not (folder / "JAGE/JAGE").is_file():
            fail(f"{archive.name} must hold one folder JAGE with its start program JAGE")
        if issues := unpack_zip.check(folder / "JAGE", links):
            fail("\n".join(issues))
        return
    if MACOS:
        command = ["/usr/bin/ditto", "-x", "-k", str(archive), str(folder)]
    elif os.name == "nt":
        command = [os.path.join(os.environ["SystemRoot"], "System32", "tar.exe"), "-xf", str(archive), "-C", str(folder)]
    elif shutil.which("unzip"):
        command = [shutil.which("unzip"), "-q", str(archive), "-d", str(folder)]
    else:
        return unpack_here(archive, folder)
    done = subprocess.run(command, capture_output=True, text=True, errors="replace")
    if done.returncode != 0:
        fail(f"{command[0]} did not unpack {archive}: {done.stdout}{done.stderr}")


def environment(work):
    env = {k: v for k, v in os.environ.items() if k in ("JAGE_SHADER_CACHE", "JAGE_RHI_NO_NATIVE_DEVICE") or not k.upper().startswith(("JAGE_", "DOTNET_", "NUGET_", "MSBUILD"))}
    home = work / "home"
    for name in ("JAGE_USER_CACHE_DIR", "JAGE_USER_DATA_DIR", "CI"):  # a person's computer: on a build machine a release build makes no key
        env.pop(name, None)
    for name in ("HOME", "USERPROFILE"):
        env[name] = str(home)
    for name, below in (("APPDATA", "AppData/Roaming"), ("LOCALAPPDATA", "AppData/Local")) if os.name == "nt" else ():
        env[name] = str(home / below)
        (home / below).mkdir(parents=True)
    home.mkdir(exist_ok=True)
    if sys.platform == "linux":
        env.update(XDG_DATA_HOME=str(home / ".local/share"), XDG_CACHE_HOME=str(home / ".cache"), XDG_CONFIG_HOME=str(home / ".config"))
    env["PATH"] = os.pathsep.join(p for p in env["PATH"].split(os.pathsep) if p and not os.path.exists(os.path.join(p, "dotnet" + EXE)))
    for name in ("http_proxy", "https_proxy", "all_proxy"):
        env[name] = env[name.upper()] = CLOSED
    env.update(JAGE_BATCH="1", JAGE_ENGINE_PARTS="ask", JAGE_EXPORT_HOME=str(work / "engines"))
    return env


def error_pixels(png):
    """pixels of the engine's error colour, magenta, in an 8 bit RGB or RGBA picture: what a missing texture or shader leaves"""
    data = pathlib.Path(png).read_bytes()
    at, width, channels, packed = 8, 0, 0, b""
    while at < len(data):
        size, kind = int.from_bytes(data[at:at + 4], "big"), data[at + 4:at + 8]
        body = data[at + 8:at + 8 + size]
        if kind == b"IHDR":
            width, channels = int.from_bytes(body[:4], "big"), {2: 3, 6: 4}.get(body[9], 0)
            if channels == 0 or body[8] != 8 or body[12] != 0:
                fail(f"{png} is no plain 8 bit RGB or RGBA picture")
        elif kind == b"IDAT":
            packed += body
        at += size + 12
    raw, stride, found = zlib.decompress(packed), width * channels, 0
    before = bytearray(stride)
    for start in range(0, len(raw), stride + 1):
        how, row = raw[start], bytearray(raw[start + 1:start + 1 + stride])
        for i in range(stride) if how else ():
            left, up, corner = (row[i - channels], before[i], before[i - channels]) if i >= channels else (0, before[i], 0)
            if how == 4:
                guess = left + up - corner
                row[i] = (row[i] + min((left, up, corner), key=lambda v: abs(guess - v))) & 255
            else:
                row[i] = (row[i] + (left, up, (left + up) // 2)[how - 1]) & 255
        found += sum(r >= 240 and g <= 16 and b >= 240 for r, g, b in zip(row[0::channels], row[1::channels], row[2::channels]))
        before = row
    return found


def holding(key_file, folders, printed):
    """what holds the private key of `key_file` besides that file: files below `folders` and the printed text, by the key's bytes, hex digits or base64"""
    digits = key_file.read_text(encoding="ascii").strip()
    seed = bytes.fromhex(digits)
    if len(seed) != 32:
        fail(f"{key_file.name} holds no key of 32 bytes")
    forms = (seed, digits.encode(), digits.upper().encode(), base64.b64encode(seed).rstrip(b"="), base64.urlsafe_b64encode(seed).rstrip(b"="))
    found = [str(p) for folder in folders for p in sorted(folder.rglob("*")) if p.is_file() and not p.is_symlink() and p != key_file and any(form in p.read_bytes() for form in forms)]
    return found + (["the printed text"] if any(form in printed.encode() for form in forms) else [])


def read_only(folder, cleanup):
    for path in [folder, *folder.rglob("*")]:
        if path.is_symlink():
            continue
        mode = stat.S_IMODE(path.stat().st_mode)
        if path.is_dir():
            cleanup.callback(path.chmod, mode)
        path.chmod(mode & ~0o222)


def files_of(folder, contents=False):
    def fingerprint(path):
        info = path.lstat()
        digest = hashlib.sha256()
        if contents and stat.S_ISREG(info.st_mode):
            with path.open("rb") as f:
                while block := f.read(1 << 20):
                    digest.update(block)
        return info.st_mode, info.st_size, info.st_mtime_ns, os.readlink(path) if path.is_symlink() else digest.digest()

    return {str(p.relative_to(folder)): fingerprint(p) for p in folder.rglob("*") if contents or not p.is_dir()}


def written(before, after, as_root):
    """what differs, and the folders without a new file that only root can add to a read-only folder"""
    differ = sorted(name for name in before.keys() | after.keys() if before.get(name) != after.get(name))
    added = [name for name in differ if as_root and name in after and stat.S_ISDIR(after[name][0]) and before.get(name, after[name])[0] == after[name][0]]
    return [name for name in differ if name not in added], added


def main():
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--version")
    parser.add_argument("--device-table")
    parser.add_argument("--engine-only", action="store_true")
    parser.add_argument("archive", type=pathlib.Path)
    parser.add_argument("folder", type=pathlib.Path, nargs="?")
    if len(sys.argv) < 2:
        print(__doc__, file=sys.stderr)
        return 2
    asked = parser.parse_args()
    archive = asked.archive.resolve()
    if asked.folder:
        for name in ("TMPDIR", "TEMP", "TMP"):
            os.environ[name] = str(asked.folder.resolve())
    with test_temp.temp_dir("full") as made, contextlib.ExitStack() as cleanup:
        work = made.resolve() / "Für JAGE"
        work.mkdir()
        unpacked = work / "JAGE Engine"
        unpack(archive, unpacked)
        engine, start = unpacked / "engine", None
        if (unpacked / "JAGE.app").is_dir():
            engine, start = unpacked / "JAGE.app/Contents/Resources/engine", unpacked / "JAGE.app/Contents/MacOS/JAGE"
            sealed = subprocess.run(["/usr/bin/codesign", "--verify", "--deep", "--strict", str(unpacked / "JAGE.app")], capture_output=True, text=True, errors="replace")
            if sealed.returncode != 0:
                fail(f"JAGE.app has no seal that verifies: {sealed.stderr.strip()}")
        elif (unpacked / "JAGE").is_dir():
            engine, start = unpacked / "JAGE" / "engine", unpacked / "JAGE" / ("JAGE" + EXE)
        linux = archive.name.endswith(".tar.xz")
        if linux:
            read_only(unpacked, cleanup)
        before = files_of(unpacked, linux)
        env = environment(work)
        guard = ["/usr/bin/sandbox-exec", "-p", SANDBOX % unpacked] if MACOS else []
        jage = str(engine / "bin" / ("jage" + EXE))

        log = []

        def step(name, *command, holds=""):
            began = time.monotonic()
            done = subprocess.run([*guard, *command], cwd=work, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=1500)
            log.append(done.stdout + done.stderr)
            if done.returncode != 0 or holds not in done.stdout:
                fail(f"{name} failed with exit {done.returncode}{f', its output does not hold {holds!r}' if holds else ''}:\n{done.stdout[-6000:]}{done.stderr[-6000:]}")
            print(f"full package: {name}: ok, {time.monotonic() - began:.1f} s", flush=True)
            return done.stdout

        def picture(name, png):
            if found := error_pixels(png):
                fail(f"{name} drew {found} pixels in the error colour: a texture or a shader is missing ({png})")

        def follows(name, *command):
            """where the live camera stands after a third of a second of walking forward and after one and a half: one that follows the character stands more than a metre further"""
            at, coop = [], name.startswith("coop")
            lobby = [{"frame": 20, "key": "Enter"}, {"frame": 40, "key": "Down Arrow"}, {"frame": 60, "key": "Enter"}] if coop else []  # ready, start
            (work / "walk.json").write_text(json.dumps([*lobby, {"frame": 110, "down": "W"}]), encoding="utf-8")
            for frames in ("130", "200"):
                out = step(f"{name}, {frames} frames", *command, "--offscreen", "--batch-mode", "--frames", frames, "--fixed-hz", "60", "--size", "640x360", "--json",
                           "--input", str(work / "walk.json"), *(["--", "--lan", "--host", "--port", "47861", "--name", "Ada"] if coop else []))
                camera = json.JSONDecoder().raw_decode(out[out.index("{"):])[0].get("camera", {})
                if not camera.get("virtual"):
                    fail(f"{name} shows no virtual camera while the character walks: {camera}")
                at.append(camera["position"])
            moved = sum((a - b) ** 2 for a, b in zip(*at)) ** 0.5
            place = [", ".join(f"{v:.2f}" for v in p) for p in at]
            if moved < 1:
                fail(f"{name}: the camera does not follow the walking character, it stands at ({place[0]}) and 70 frames later at ({place[1]})")
            print(f"full package: {name}: the camera follows the walking character, from ({place[0]}) to ({place[1]}), {moved:.2f} m in 70 frames", flush=True)

        def untouched():
            step("engine verify at the end", jage, "engine", "verify", holds=" verifies: ")
            after = files_of(unpacked, linux)
            wrong, folders = written(before, after, linux and os.geteuid() == 0)
            if wrong:
                fail(f"a step wrote into the engine's folder: {wrong[:5]}")
            if folders:
                print(f"full package: root, whom a read-only folder does not stop, touched folders without a new file: {folders[:5]}", flush=True)
            if linux:
                print(f"full package: {len(after)} entries unchanged in the read-only folder {unpacked}", flush=True)
            fetched = [str(p.relative_to(work)) for p in (work / "engines").rglob("*") if p.is_file()] if (work / "engines").exists() else []
            if fetched:
                fail(f"the engines' home is no longer empty: {fetched[:5]}")

        platform = "macos" if MACOS else "windows" if os.name == "nt" else "linux"
        if asked.version:
            step("version", jage, "version", holds=f"JAGE Engine {asked.version}+")
        blind = asked.device_table and subprocess.run([jage, "rhi-info", "--backend", {"macos": "metal", "windows": "d3d12"}.get(platform, "vulkan")], cwd=work, env=env, capture_output=True).returncode != 0
        if blind:
            print("full package: the engine draws with no graphics device of this machine", flush=True)
        drawn = sys.platform != "linux" and not blind
        shown = drawn or (linux and not blind)
        mode = "--offscreen" if shown else "--headless"
        opens = [str(start), "editor"] if MACOS else [str(start)]  # the Mac's start program hands an option on to the command line
        if start and blind:
            step("start of the application without a picture", *opens, "--headless", "--frames", "2")
        elif start:
            step("start of the application", *opens, "--headless", "--frames", "2", "--screenshot", str(work / "start.png"))
            picture("the application's first page", work / "start.png")
        if linux:
            entry = pathlib.Path(env["XDG_DATA_HOME"]) / "applications/io.jage.engine.desktop"
            if entry.exists():
                fail("the launcher added a desktop entry without being asked")
            quiet = {name: value for name, value in env.items() if name not in ("DISPLAY", "WAYLAND_DISPLAY")}
            entry.parent.mkdir(parents=True, exist_ok=True)
            entry.write_text("[Desktop Entry]\nName=Another\n", encoding="utf-8")
            foreign = subprocess.run([start, "--install-desktop"], cwd=work, env=quiet, capture_output=True, text=True, timeout=30)
            if not foreign.returncode or str(entry) not in foreign.stderr or "Name=Another" not in entry.read_text(encoding="utf-8"):
                fail(f"a desktop entry of another program is not kept and named: {foreign.stderr}")
            entry.unlink()
            step("add the desktop entry", str(start), "--install-desktop")
            entry.write_text(entry.read_text(encoding="utf-8").replace(str(start.parent), "/an/older/JAGE"), encoding="utf-8")
            step("add the desktop entry again after JAGE moved", str(start), "--install-desktop")
            lines = entry.read_text(encoding="utf-8").splitlines()
            icon = start.with_name("JAGE.png")
            if f'Exec="{start}"' not in lines or f"Icon={icon}" not in lines or not icon.is_file():
                fail("the desktop entry does not name this launcher and its icon")
            absent = dict(quiet, VK_DRIVER_FILES=str(work / "missing.json"), VK_ICD_FILENAMES=str(work / "missing.json"))
            failed = subprocess.run([start], cwd=work, env=absent, capture_output=True, text=True, timeout=30)
            if not failed.returncode or failed.stdout or len(failed.stderr.splitlines()) != 1 or "Vulkan 1.3" not in failed.stderr:
                fail(f"no clear message for a missing Vulkan driver: {failed.stderr}")
            print(f"full package: missing driver: {failed.stderr.strip()}", flush=True)
        step("engine verify", jage, "engine", "verify", holds=" verifies: ")
        parts = json.loads(step("engine part list", jage, "engine", "part", "list", "--json"))
        missing = [p["name"] for p in parts["parts"] if not p["installed"]]
        if missing or not parts["parts"]:
            fail(f"the package lacks its parts {missing}" if missing else "the package names no parts")
        if asked.engine_only:
            untouched()
            print(f"full package: {archive.name}, {archive.stat().st_size / 1e6:.1f} MB: the engine starts and is complete")
            return 0
        # without a device: what the package lacks shows all the same, and the frames would take minutes
        env["JAGE_RHI_NO_NATIVE_DEVICE"] = "1"
        step("test scene", jage, "test-scene", "--headless", "--report", str(work / "probes.json"))
        del env["JAGE_RHI_NO_NATIVE_DEVICE"]
        skipped = [f"{p['subsystem']}/{p['name']}" for p in json.loads((work / "probes.json").read_text(encoding="utf-8"))["probes"] if "skipped" in p]
        if skipped != SKIPPED_PROBES:
            fail(f"the engine skips the probes {skipped}, not {SKIPPED_PROBES}")
        step("new", jage, "new", "FirstGame", "--template", "game", "--folder", str(work / "FirstGame"))
        step("script build", jage, "script", "build", "FirstGame")
        step("script test", jage, "script", "test", "--project", "FirstGame", holds=" passed, 0 failed")
        step("play", jage, "play", "FirstGame", mode, "--frames", "6", "--fixed-hz", "60", "--size", "640x360", "--fail-on", "warning", holds="played 6 frames")
        if shown:
            step("editor", jage, "editor", "FirstGame", "--headless", "--frames", "2", "--screenshot", str(work / "editor.png"))
            picture("the editor", work / "editor.png")
        settings = work / "FirstGame" / "project.json"
        project = json.loads(settings.read_text(encoding="utf-8"))
        project.setdefault("settings", {}).setdefault("build", {})["fonts"] = {"languages": ["ja"]}
        settings.write_text(json.dumps(project, indent=2) + "\n", encoding="utf-8")
        if blind:
            step("shaders of the game", jage, "build", "FirstGame", "--platform", platform, "--shaders-only", "--device-table", asked.device_table)
        else:
            step("build", jage, "build", "FirstGame", "--platform", platform, "--out", "out")
            if not any((work / "out").rglob("NotoSansJP-Regular.otf")):
                fail("the build for Japanese ships no NotoSansJP-Regular.otf")
            player = built_game(work / "out")[1]
            step("the built game", str(player), mode, "--batch-mode", "--frames", "6", "--fixed-hz", "60", "--size", "640x360", holds="played 6 frames")
            if drawn:  # the rigs are components the player links, so the built game counts, not only jage play
                follows("game played", jage, "play", "FirstGame")
                follows("game built", str(player))
                step("new coop", jage, "new", "CoopGame", "--template", "coop", "--folder", str(work / "CoopGame"))
                step("build coop", jage, "build", "CoopGame", "--platform", platform, "--out", "coop", "--development", "--coreclr")
                follows("coop played", jage, "play", "CoopGame")
                follows("coop built", str(built_game(work / "coop")[1]))
        step("server build", jage, "build", "FirstGame", "--platform", platform, "--server", "--out", "server")
        step("the built server", str(built_game(work / "server")[1]), "--headless", "--batch-mode", "--frames", "6", "--fixed-hz", "60", holds="played 6 frames")
        if not blind:
            step("new project for a release", jage, "new", "MyGame", "--template", "game", "--folder", str(work / "MyGame"))
            step("release build", jage, "build", "MyGame", "--platform", platform, "--release", "--out", "release")
            released = built_game(work / "release")[1]
            step("the release", str(released), mode, "--batch-mode", "--frames", "6", "--fixed-hz", "60", "--size", "640x360", holds="played 6 frames")
            step("verify the release", jage, "verify", "release")
            keys = sorted((work / "home").rglob("release-keys/*.key"))
            if len(keys) != 1:
                fail(f"the first release build made {len(keys)} key files in this user's folder, not one")
            if open_in := holding(keys[0], [work / "MyGame", work / "release", work / "home"], "".join(log)):
                fail(f"the release's private key lies outside its file, in {open_in[:5]}")
            print("full package: the release's private key lies in its own file alone, not in the project, the build, the user's other files or the output", flush=True)
        untouched()
    print(f"full package: {archive.name}, {archive.stat().st_size / 1e6:.1f} MB, works alone" + (" as far as a machine without a graphics device shows: "
          "no picture was drawn and no game of a person's built or played" if blind else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
