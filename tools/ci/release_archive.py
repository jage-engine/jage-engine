#!/usr/bin/env python3
"""A release of the engine and its rehearsal (manual 01, "How a release is made"). .github/workflows/release.yml calls:

  release_archive.py plan <tag>                the tag has the form v<major>.<minor>.<patch>, is annotated and stands on main, and its tree holds the text of the
                                               release (docs/releases/<version>.md) and the public keys (tools/ci/release-keys.txt). Prints version=<version>.
                                               With refs/heads/main in place of a tag it is a rehearsal: the version is the one of the newest text
  release_archive.py player <folder> <preset> [<version>]   a phone's player (android-arm64 and android-arm32 on Linux, ios-arm64 on a Mac), its libraries without
                                               their symbols, as <folder>/player/<name>.tar; what was taken off lies in <folder>/symbols
  release_archive.py build <folder> [<version> [--players <folder of these tar files>]]   this system's engine, built and installed, completed with the shaders of the templates and packed by
                                               engine_zip.py as the archive a person gets, in <folder>/files. Without a version the tags name it. The Mac archive
                                               carries no signature of Apple's yet and says so in its name: sign-mac.sh signs it. The engine's own package is
                                               signed with a key made here, which only this engine takes and which ends with this run. With --players it
                                               packs each player too and names it in the engine's own list: <folder>/players has their checksums, on Linux
                                               the packages as well
  release_archive.py players <folder> <version> [--without-mac]   the engines of all systems name the same bytes for each player: the packages and one checksum
                                               each go to <folder>/files
  release_archive.py start <folder>            that archive unpacked into an empty folder: its application starts and the engine in it is complete
  release_archive.py walk <folder>             the same, and a project made, played and built with it as a person does (full_package_walk.py)
  release_archive.py collect <files> <tag> [--without-mac]   the archives of all systems are there and match their checksums: writes SHA256SUMS and the text of
                                               the release, notes.md. --without-mac: the Mac archive is built elsewhere and comes into the draft by hand
  release_archive.py draft <files> <tag> <attestation>   the draft of the release on GitHub, made or filled again. A published release keeps its files
  release_archive.py publish <files> <tag>     the draft is public, once GitHub holds exactly the files of SHA256SUMS, the list and the statement, each with its checksum

After each step it prints the seconds, the free space and the least free space of the step. Exit 1 with one sentence when something is wrong."""
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tarfile
import threading
import time

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
from one_time_key import new_seed, public_key  # noqa: E402

TAG = re.compile(r"v((?:0|[1-9]\d*)\.(?:0|[1-9]\d*)\.(?:0|[1-9]\d*))")
KEY_FILE = HERE / "release-keys.txt"
KEYS = ("JAGE_EXPORT_PUBLIC_KEY", "JAGE_EXPORT_LICENSED_KEY", "JAGE_PACKAGE_PUBLIC_KEY", "JAGE_PACKAGE_LICENSED_KEY")
WINDOWS, MACOS = os.name == "nt", sys.platform == "darwin"
SYSTEM = "windows" if WINDOWS else "macos" if MACOS else "linux"
PRESET = {"windows": "windows-clangcl", "macos": "macos-clang", "linux": "linux-clang"}[SYSTEM]
# GB the disk has to have free before a build: what one took at its largest, with a reserve
ROOM = {"linux": 7, "macos": 8, "windows": 10}
ENDINGS = ("linux.tar.xz", "macos.zip", "windows.zip")
# the players a release brings beside the engines: the preset that builds one and the platform its package installs
PLAYERS = {"android-arm64": "android-arm64-v8a", "android-arm32": "android-armeabi-v7a", "ios-arm64": "ios"}
PLAYER_ENDINGS = tuple(f"player-{name}.jageexport" for name in sorted(PLAYERS.values()))
REPOSITORY = "jage-engine/jage-engine"
UNSIGNED = "macos-unsigned.zip"  # what the build makes, and what a repository without a signing team releases
MAIN = "refs/heads/main"
LIST, STATEMENT = "SHA256SUMS", "attestation.json"
# line tables name every place of a stack; whole debug information needs several times the space and changes no instruction
LINES = "/O2 /Ob2 /DNDEBUG -gline-tables-only -gcodeview" if WINDOWS else "-O2 -DNDEBUG -gline-tables-only"


class Stop(Exception):
    pass


class Report:
    """seconds and free space of each step"""

    def __init__(self, folder):
        self.folder, self.began = folder, time.monotonic()
        self.lowest = self.free()
        self.ended = threading.Event()
        threading.Thread(target=self.watch, daemon=True).start()

    def free(self):
        return shutil.disk_usage(self.folder).free

    def watch(self):
        while not self.ended.wait(5):
            self.lowest = min(self.lowest, self.free())

    def step(self, name):
        free = self.free()
        print(f"release {SYSTEM} {name}: {time.monotonic() - self.began:.0f} s, free {free / 1e9:.1f} GB, least {min(free, self.lowest) / 1e9:.1f} GB", flush=True)
        self.lowest = free


def run(*command, env=None, quiet=False):
    """runs the command, its output into the log or, with quiet, only when it fails"""
    done = subprocess.run([str(c) for c in command], cwd=ROOT, env=env, stdout=subprocess.PIPE if quiet else None, stderr=subprocess.STDOUT if quiet else None,
                          text=True, encoding="utf-8", errors="replace")
    if done.returncode:
        raise Stop(f"{pathlib.Path(str(command[0])).name} {' '.join(str(c) for c in command[1:4])} ended with exit {done.returncode}" + (f":\n{done.stdout[-6000:]}" if quiet else ""))
    return done.stdout


def said(*command, **options):
    done = subprocess.run([str(c) for c in command], cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace", **options)
    return done.returncode, done.stdout.strip(), done.stderr.strip()


def script(name, *arguments):
    return [sys.executable, "-X", "utf8", "-I", HERE / name, *arguments]


def drop(folder):
    """removes a folder of this run; a program that has not let go of a file yet gets a moment"""
    for _ in range(10):
        shutil.rmtree(folder, ignore_errors=True)
        if not folder.exists():
            return
        time.sleep(1)
    print(f"release: {folder} is still there", flush=True)


def version_of(tag):
    named = TAG.fullmatch(tag)
    if not named:
        raise Stop(f"{tag} names no release: a tag of a release is v<major>.<minor>.<patch>, such as v0.2.0")
    return named[1]


def public_keys():
    file = KEY_FILE
    if not file.is_file():
        raise Stop(f"{file.name} is not there: it holds the public keys the engine trusts")
    lines = [line.strip() for line in file.read_text(encoding="utf-8").splitlines() if line.strip() and not line.startswith("#")]
    keys = dict(line.split("=", 1) for line in lines if "=" in line)
    if empty := [name for name in KEYS if keys.get(name) == "none"]:
        raise Stop(f"{file.name} holds no public key for {', '.join(empty)}: the owner of the keys puts them there before a version gets its tag")
    if sorted(keys) != sorted(KEYS) or len(lines) != len(KEYS) or len(set(keys.values())) != len(KEYS) or not all(re.fullmatch("[0-9a-f]{64}", k) for k in keys.values()):
        raise Stop(f"{file.name} does not hold four different public keys of 64 hex digits: {', '.join(KEYS)}")
    return keys


def notes_of(version):
    file = ROOT / "docs" / "releases" / f"{version}.md"
    if not file.is_file() or not file.read_text(encoding="utf-8").strip():
        raise Stop(f"this tree has no docs/releases/{version}.md, the text of the release")
    return file.read_text(encoding="utf-8").strip() + "\n"


def newest_text():
    """the version this tree is ready for"""
    versions = [named[1] for file in (ROOT / "docs" / "releases").glob("*.md") if (named := TAG.fullmatch(f"v{file.stem}"))]
    if not versions:
        raise Stop("this tree has no docs/releases/<version>.md, which names the version of a rehearsal")
    return max(versions, key=lambda version: [int(part) for part in version.split(".")])


def started_with():
    """a run of GitHub builds the commit it was started with, whatever its tag names by now"""
    if want := os.environ.get("GITHUB_SHA"):
        head = said("git", "rev-parse", "HEAD")[1]
        if said("git", "rev-parse", "--verify", "-q", f"{want}^{{commit}}")[1] != head:
            raise Stop(f"this run was started with commit {want[:12]}, and its checkout is commit {head[:12]}: the tag was moved since")


def plan(ref):
    if ref == MAIN:
        version = newest_text()
        started_with()
    else:
        version = released(ref.removeprefix("refs/tags/"))
    public_keys()
    notes_of(version)
    print(f"version={version}")


def released(tag):
    """the version of a tag that makes a release"""
    version = version_of(tag)
    started_with()
    code, kind, _ = said("git", "cat-file", "-t", f"refs/tags/{tag}")
    if code or kind != "tag":
        raise Stop(f"{tag} is no annotated tag of this checkout: the engine reads its version from an annotated one (git tag -a)")
    commit = said("git", "rev-parse", f"refs/tags/{tag}^{{commit}}")[1]
    if said("git", "rev-parse", "HEAD")[1] != commit:
        raise Stop(f"the checkout is not the commit of {tag}")
    if said("git", "rev-parse", "--verify", "-q", "refs/remotes/origin/main")[0]:
        raise Stop("this checkout does not know main, so nothing says that the tag stands on it")
    if said("git", "merge-base", "--is-ancestor", commit, "refs/remotes/origin/main")[0]:
        raise Stop(f"{tag} stands on commit {commit[:12]}, which is not on main: a release is made from main alone")
    return version


def sha256(file):
    digest = hashlib.sha256()
    with file.open("rb") as source:
        while block := source.read(1 << 20):
            digest.update(block)
    return digest.hexdigest()


def write_checksum(file):
    file.with_name(file.name + ".sha256").write_bytes(f"{sha256(file)}  {file.name}\n".encode())


def mac_table():
    """the Mac the engine has a table of: on a Mac without a graphics device of its own the templates' shaders are the ones that Mac asks for"""
    tables = json.loads((ROOT / "engine/rhi/data/start_devices.json").read_text(encoding="utf-8"))["tables"]
    return next(t["device"] for t in tables if t["backend"] == "metal")


def draws(jage):
    """whether this machine has a graphics device the engine draws with; Linux builds a game on Mesa's software device, Windows on its own"""
    if SYSTEM == "linux":
        return True
    code, out, err = said(jage, "rhi-info", "--backend", "metal" if MACOS else "d3d12")
    why = (err or out or "it names no reason").splitlines()[-1]
    if code and WINDOWS:
        raise Stop(f"this machine has no graphics device for the engine: {why}")
    if code:
        print(f"::warning::This Mac has no graphics device for the engine: {why}. The shaders are the ones {mac_table()} asks for, and no game is built here", flush=True)
    return code == 0


def person_runs(jage, project, cache, picture):
    """the shaders of a person's first minutes, on the systems whose archive brings them"""
    env = dict(os.environ, JAGE_SHADER_CACHE=str(cache))
    run(jage, "play", project, "--offscreen", "--frames", "3", "--json", env=env, quiet=True)
    for opened in ([project], []):
        run(jage, "editor", *opened, "--headless", "--frames", "3", "--screenshot", picture, env=env, quiet=True)


def add_shaders(jage, install, work, report):
    """what the templates and the editor compile goes into the engine, so the first start of an unchanged one compiles nothing (manual 07, "The shaders an engine brings")"""
    templates = sorted(p.parent.name for p in (install / "share/jage/templates").glob("*/template.json"))
    if not templates:
        raise Stop("the installed engine holds no project template (share/jage/templates)")
    drawn, cache = draws(jage), work / "set-cache"
    cache.mkdir(parents=True)
    games, caches = [], ["--cache", cache]
    for template in templates:
        game = work / "set-game" / template
        run(jage, "new", "EngineSet", "--template", template, "--folder", game, quiet=True)
        if drawn:
            run(jage, "build", game, "--platform", SYSTEM, "--out", work / "set-out", "--development", "--coreclr", quiet=True)
            drop(work / "set-out")
        else:
            run(jage, "build", game, "--platform", SYSTEM, "--shaders-only", "--device-table", mac_table())
        if drawn and SYSTEM != "linux":
            person_runs(jage, game, cache, work / "editor.png")
        games.append(game)
        caches += ["--cache", game / "cache/build" / f"shaders-{SYSTEM}"]
        report.step(f"shaders of the template {template}")
    if MACOS:
        run(jage, "engine", "metal-set", *games, "--out", install / "share/jage/metal")
    run(jage, "shader-set", "--out", install / "share/jage/compiled-shaders", *caches)
    drop(work / "set-game")
    drop(cache)


def without_layer(install):
    """neither the engine nor the player runtime in it holds Direct3D 12's debug layer (manual 08); a check that does not run ends the build too"""
    run(*script("check_windows_build.py", "layer", install), quiet=True)


def room(folder):
    free = shutil.disk_usage(folder).free / 1e9
    if free < ROOM[SYSTEM]:
        raise Stop(f"{free:.1f} GB are free, and building the archive takes up to {ROOM[SYSTEM]} GB on this system: make room and start it again")


def release_options(keys, version):
    options = [f"-D{name}={value}" for name, value in keys.items()]
    options += [f"-DJAGE_VERSION={version}", "-DJAGE_COMPILER_CACHE=off", "-DJAGE_BUILD_TESTS=OFF", "-DJAGE_BUILD_TREE=OFF", "-DJAGE_PYTHON=off"]
    return options + [f"-DCMAKE_{language}_FLAGS_RELWITHDEBINFO={LINES}" for language in ("C", "CXX")]


def begin(folder, version):
    """what a build of a release checks first; the public keys"""
    if version:
        version_of(f"v{version}")
    started_with()
    room(ROOT)
    keys = public_keys()
    if folder.exists() and any(folder.iterdir()):
        raise Stop(f"{folder} is not empty")
    # what a release holds is compiled here: no shader and no derivation of a cache server
    os.environ["JAGE_CACHE_SERVER"] = "off"
    return keys


def programs_of(folder):
    """the ELF and the Mach-O files below a folder"""
    found = []
    for file in sorted(p for p in folder.rglob("*") if p.is_file() and not p.is_symlink()):
        with file.open("rb") as source:
            if source.read(4) in (b"\x7fELF", b"\xcf\xfa\xed\xfe"):
                found.append(file)
    return found


def take_symbols(runtime, symbols):
    """the symbol tables of a player's programs and libraries go into `symbols`, for crash reports; an app carries none of them"""
    ndk = os.environ.get("ANDROID_NDK_ROOT", "")
    tool = None if MACOS or not ndk else next(pathlib.Path(ndk).glob("toolchains/llvm/prebuilt/*/bin/llvm-strip"), None)
    if not MACOS and tool is None:
        raise Stop("ANDROID_NDK_ROOT names no Android NDK: tools/ci/android_ndk.sh loads it")
    programs = programs_of(runtime)
    if not any("jage" in file.name for file in programs):
        raise Stop(f"{runtime} holds no program of the player")
    for file in programs:
        keep, before = symbols / file.relative_to(runtime), file.stat().st_size
        keep.parent.mkdir(parents=True, exist_ok=True)
        if MACOS:
            run("xcrun", "dsymutil", file, "-o", f"{keep}.dSYM", quiet=True)
            run("xcrun", "strip", "-S", "-x", file, quiet=True)
        else:
            shutil.copy2(file, keep)
            run(tool, "--strip-unneeded", file, quiet=True)
        print(f"release {SYSTEM}: {file.relative_to(runtime)} {before / 1e6:.1f} MB, without its symbols {file.stat().st_size / 1e6:.1f} MB", flush=True)


def player(folder, preset, version=""):
    if preset not in PLAYERS or WINDOWS or (preset == "ios-arm64") != MACOS:
        raise Stop(f"{preset} is no player this system builds: android-arm64 and android-arm32 on Linux, ios-arm64 on a Mac")
    keys = begin(folder, version)
    (folder / "player").mkdir(parents=True)
    report = Report(folder)
    built = ROOT / "build" / f"release-{preset}"
    run(*script("check_package_commit.py", "tree", ROOT))
    run("cmake", "--preset", preset, "-B", built, *release_options(keys, version))
    report.step("configure")
    run("cmake", "--build", built, "--target", "jage_player_runtime")
    report.step("build")
    runtime = built / "player" / "runtime"
    told, commit = json.loads((runtime / "runtime.json").read_text(encoding="utf-8")), said("git", "rev-parse", "HEAD")[1]
    name = "-".join(filter(None, (told["platform"], told.get("abi"))))
    if name != PLAYERS[preset] or not commit.startswith(told["commit"]) or version and told["version"] != version:
        raise Stop(f"the player is {name} {told['version']} of commit {told['commit']}, not {PLAYERS[preset]} {version} of {commit[:12]}")
    take_symbols(runtime, folder / "symbols")
    archive = folder / "player" / f"{name}.tar"
    with tarfile.open(archive, "w") as tar:
        tar.add(runtime, arcname=".")
    drop(built)
    report.step(f"{archive.name} of {archive.stat().st_size / 1e6:.1f} MB")


def add_players(jage, install, players, out, version, work, report):
    """each player packed with the engine just built, its row in the list this engine takes its players by (manual 28, "The players of a release")"""
    archives = sorted(players.glob("*.tar"))
    if sorted(p.stem for p in archives) != sorted(PLAYERS.values()):
        raise Stop(f"{players} does not hold the players {', '.join(sorted(PLAYERS.values()))}: {', '.join(p.name for p in archives) or 'nothing'}")
    address = f"https://github.com/{os.environ.get('GITHUB_REPOSITORY') or REPOSITORY}/releases/download/v{version}/"
    out.mkdir()
    # the packages of the three systems are the same bytes: Linux hands them on, each system says what it made
    packages = out if SYSTEM == "linux" else work / "packages"
    for archive in archives:
        runtime, package = work / "players" / archive.stem, packages / f"JAGE-{version}-player-{archive.stem}.jageexport"
        runtime.mkdir(parents=True)
        with tarfile.open(archive) as tar:
            tar.extractall(runtime, filter="data")
        run(jage, "export", "pack", "--runtime", runtime, "--out", package, "--listed", install / "share/jage/players.json", "--address", address)
        (out / f"{package.name}.{SYSTEM}.sha256").write_bytes(f"{sha256(package)}  {package.name}\n".encode())
    report.step("players")


def same_players(folder, version, with_mac=True):
    version_of(f"v{version}")
    files = folder / "files"
    files.mkdir()
    for name in (f"JAGE-{version}-{ending}" for ending in PLAYER_ENDINGS):
        if not (folder / name).is_file():
            raise Stop(f"{name} is not there")
        row = f"{sha256(folder / name)}  {name}\n"
        for system in ("linux", "macos", "windows") if with_mac else ("linux", "windows"):
            told = folder / f"{name}.{system}.sha256"
            if not told.is_file() or told.read_text(encoding="utf-8") != row:
                raise Stop(f"the engine for {system} {'names other bytes for' if told.is_file() else 'has not named'} {name}: it would refuse the player of this release")
        (folder / name).rename(files / name)
        write_checksum(files / name)
        print(row, end="")


def build(folder, version="", players=None):
    keys = begin(folder, version)
    work, files = folder / "work", folder / "files"
    for made in (work, files):
        made.mkdir(parents=True)
    report = Report(folder)
    report.step("start")
    built, install = ROOT / "build" / f"release-{PRESET}", work / "install"
    run(*script("check_package_commit.py", "tree", ROOT))
    # the key of the engine's own package: this engine takes it for its own files alone, and nobody has it after this run
    seed = new_seed()
    options = [*release_options(keys, version), f"-DJAGE_ENGINE_BUILD_KEY={public_key(seed).hex()}"]
    options += ["-DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT="] if WINDOWS else []  # it would add /Zi, the whole of it
    # the Linux engine is built in the Steam Runtime's image, so it and the games it builds run on older systems (manual 28, "Linux clients")
    toolchain = [HERE / "steam-runtime" / "run.sh"] if SYSTEM == "linux" else []
    options += ["-DJAGE_LINUX_PORTABLE=ON"] if toolchain else ["-DJAGE_LINK_JOBS=1" if MACOS else "-DJAGE_LINK_JOBS=2"]
    run(*toolchain, "cmake", "--preset", PRESET, "-B", built, *options)
    report.step("configure")
    run(*toolchain, "cmake", "--build", built)
    report.step("build")
    # DXC compiles a Windows game's shaders here, lld links a Linux game's C# on a Mac (manual 07, "DXC"; manual 28, "Linux clients")
    for target in ("jage_dxc", "jage_lld") if MACOS else ("jage_dxc",) if toolchain else ():
        run(*toolchain, "cmake", "--build", built, "--target", target)
        report.step(target)
    run(*toolchain, "cmake", "--install", built, "--prefix", install, quiet=True)
    jage = install / "bin" / ("jage.exe" if WINDOWS else "jage")
    run(*script("check_package_commit.py", "stamp", ROOT, jage))
    run(*script("check_start_set.py", install / "share/jage"))
    report.step("install")
    add_shaders(jage, install, work, report)
    if WINDOWS:
        # a crash report of the engine is read with these (manual 28, "A crash report of the engine's own programs")
        run(*script("engine_symbols.py", "collect", install, built, folder / "symbols"))
    without_layer(install)
    if players:
        add_players(jage, install, players, folder / "players", version, work, report)
    person = work / "person.jageexport"
    run(jage, "engine", "pack", "--out", person, env=dict(os.environ, JAGE_EXPORT_SIGNING_KEY=seed.hex()))
    run(sys.executable, "-X", "utf8", "-I", ROOT / "tools/gates/jage_manual.py", "--check-engine", install / "share/jage/docs")
    launcher = []
    if toolchain:
        run(*toolchain, "clang", "-std=c11", "-Os", "-Wall", "-Wextra", "-Werror", "-s", HERE / "linux_start.c", "-ldl", "-o", built / "JAGE")
        launcher = ["--linux-launcher", work / "JAGE"]
        shutil.copy2(built / "JAGE", work / "JAGE")
    drop(install)
    drop(built)
    if os.environ.get("RUNNER_ENVIRONMENT") == "github-hosted":
        drop(ROOT / "build")
    report.step("package")
    made = pathlib.Path(run(*script("engine_zip.py", *launcher, person, files), quiet=True).strip().splitlines()[-1])
    if MACOS:
        made.with_name(made.name + ".sha256").unlink()
        made = made.rename(made.with_name(made.name.replace("macos.zip", UNSIGNED)))
        write_checksum(made)
    drop(work)
    report.step(f"{made.name} of {made.stat().st_size / 1e6:.1f} MB")


def walk(folder, engine_only=False):
    archives = [p for p in (folder / "files").iterdir() if p.name.endswith((*ENDINGS, UNSIGNED))]
    if len(archives) != 1:
        raise Stop(f"{folder / 'files'} holds {len(archives)} archives, not the one of this system")
    version = re.fullmatch(r"JAGE-(.+?)-(?:linux|macos|windows)\b.*", archives[0].name)[1]
    room = folder / "walk"
    room.mkdir()
    report = Report(folder)
    run(*script("full_package_walk.py", "--version", version, *(["--device-table", mac_table()] if MACOS else []), *(["--engine-only"] if engine_only else []), archives[0], room))
    drop(room)
    report.step("start" if engine_only else "walk")


def checksums(files, version, endings=ENDINGS):
    """{name: sha256} of the archives, each as its own checksum file says"""
    names = [f"JAGE-{version}-{ending}" for ending in endings]
    there = sorted(p.name for p in files.iterdir())
    if there != sorted(names + [f"{name}.sha256" for name in names]):
        raise Stop(f"the files of {version} are not complete, or something else lies beside them: {', '.join(there) or 'nothing'}")
    found = {name: sha256(files / name) for name in names}
    for name, digest in found.items():
        if (files / f"{name}.sha256").read_text(encoding="utf-8") != f"{digest}  {name}\n":
            raise Stop(f"{name} is not the file its checksum was taken from")
    return found


def text_of_release(notes, repository, version, mac):
    """mac: the ending of the Mac archive, None when it comes into the draft by hand"""
    of_mac = {"macos.zip": "The same run signed the Mac app, and Apple checked it for malware.",
              UNSIGNED: "The Mac app is not signed. macOS opens it after you have chosen **Open Anyway** under **System Settings > Privacy & Security**.",
              None: "The Mac file was built on SilentFuture's own Mac from the same tag and has no attestation of GitHub's. SilentFuture signed it, and Apple checked it "
                    "for malware."}[mac]
    return f"""{notes}
## Where these files come from

GitHub built {"them" if mac else "the files for Windows and Linux"} from the tag `v{version}` with the workflow `release.yml` of this repository. {of_mac}

The files with `player` in their name are the parts of JAGE that run a game on Android and iOS. You need not load them by hand: JAGE does it when you build for a phone.

`{LIST}` lists the checksums, and `{STATEMENT}` is GitHub's signed statement about the files. With GitHub's command line tool you can check a file against it:

```sh
gh attestation verify JAGE-{version}-windows.zip --repo {repository} --bundle {STATEMENT}
```
"""


def collect(files, tag, repository, with_mac=True):
    version = version_of(tag)
    started_with()
    mac = None if not with_mac else UNSIGNED if (files / f"JAGE-{version}-{UNSIGNED}").exists() else "macos.zip"
    found = checksums(files, version, [e for e in ENDINGS if "macos" not in e] + ([mac] if mac else []) + list(PLAYER_ENDINGS))
    (files / LIST).write_bytes("".join(f"{digest}  {name}\n" for name, digest in sorted(found.items())).encode())
    (files.parent / "notes.md").write_bytes(text_of_release(notes_of(version), repository, version, mac).encode())
    print((files / LIST).read_text(encoding="utf-8"), end="")


def goods(files):
    """what a release holds. The .sha256 files belong to the way between the jobs: in a release the list alone names the checksums"""
    return sorted(p for p in files.iterdir() if p.suffix != ".sha256")


def on_github(tag, repository):
    """(whether it is a draft, its files and their checksums) of the release of this tag, or None when there is none"""
    code, out, err = said("gh", "release", "view", tag, "--repo", repository, "--json", "isDraft,assets")
    if code and "release not found" in err:
        return None
    if code:
        raise Stop(f"GitHub does not say whether {tag} has a release: {err}")
    there = json.loads(out)
    return there["isDraft"], {asset["name"]: (asset.get("digest") or "no checksum").removeprefix("sha256:") for asset in there["assets"]}


def draft(files, tag, attestation, repository):
    version = version_of(tag)
    shutil.copyfile(attestation, files / STATEMENT)
    title, notes = f"JAGE {version}", files.parent / "notes.md"
    there = on_github(tag, repository)
    if there is None:
        run("gh", "release", "create", tag, "--repo", repository, "--draft", "--verify-tag", "--title", title, "--notes-file", notes)
    else:
        is_draft, held = there
        if not is_draft:
            raise Stop(f"{title} is published, and a published release keeps its files")
        run("gh", "release", "edit", tag, "--repo", repository, "--draft", "--title", title, "--notes-file", notes)
        for name in held:  # the last try may have left a file this one does not make
            run("gh", "release", "delete-asset", tag, name, "--repo", repository, "--yes")
    run("gh", "release", "upload", tag, "--repo", repository, *goods(files))
    print(f"the draft of {title} holds {len(goods(files))} files")


def publish(files, tag, repository):
    title = f"JAGE {version_of(tag)}"
    made = {file.name: sha256(file) for file in goods(files)}
    rows = dict(reversed(row.split("  ", 1)) for row in (files / LIST).read_text(encoding="utf-8").splitlines())
    if {name: digest for name, digest in made.items() if name not in (LIST, STATEMENT)} != rows or not {LIST, STATEMENT} <= set(made):
        raise Stop(f"{title} stays a draft: {files} does not hold the files of {LIST}, the list and the statement alone")
    there = on_github(tag, repository)
    if there is None or not there[0]:
        raise Stop(f"{tag} has no draft to publish")
    if wrong := sorted({name for name, _ in there[1].items() ^ made.items()}):
        raise Stop(f"{title} stays a draft: what GitHub holds of it is not what this run made: {', '.join(wrong)}")
    run("gh", "release", "edit", tag, "--repo", repository, "--draft=false", "--tag", tag, "--verify-tag")  # without --tag nothing is verified
    there = on_github(tag, repository)
    if there is None or there[0]:
        raise Stop(f"GitHub took the order to publish {title}, and it is still a draft")
    print(f"{title} is public: https://github.com/{repository}/releases/tag/{tag}")


def main(argv):
    repository = os.environ.get("GITHUB_REPOSITORY", "")
    try:
        step, given = argv[1] if len(argv) > 1 else "", argv[2:]
        if step == "plan" and len(given) == 1:
            plan(given[0])
        elif step == "player" and len(given) in (2, 3):
            player(pathlib.Path(given[0]).resolve(), *given[1:])
        elif step == "build" and len(given) == 4 and given[2] == "--players":
            build(pathlib.Path(given[0]).resolve(), given[1], players=pathlib.Path(given[3]).resolve())
        elif step == "build" and len(given) in (1, 2):
            build(pathlib.Path(given[0]).resolve(), *given[1:])
        elif step == "players" and (len(given) == 2 or given[2:] == ["--without-mac"]):
            same_players(pathlib.Path(given[0]).resolve(), given[1], with_mac=len(given) == 2)
        elif step in ("start", "walk") and len(given) == 1:
            walk(pathlib.Path(given[0]).resolve(), engine_only=step == "start")
        elif step == "collect" and (len(given) == 2 or given[2:] == ["--without-mac"]):
            collect(pathlib.Path(given[0]).resolve(), given[1], repository, with_mac=len(given) == 2)
        elif step == "draft" and len(given) == 3:
            draft(pathlib.Path(given[0]).resolve(), given[1], pathlib.Path(given[2]), repository)
        elif step == "publish" and len(given) == 2:
            publish(pathlib.Path(given[0]).resolve(), given[1], repository)
        else:
            print(__doc__, file=sys.stderr)
            return 2
    except Stop as stop:
        print(f"release: {stop}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
