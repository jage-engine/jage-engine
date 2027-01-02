#!/usr/bin/env python3
"""The release workflow and the steps of release_archive.py that need no build (manual 01, "How a release is made"): which tags make a release and what a rehearsal
is called, the public keys, the checksums and the text, a second run on a draft and on a published release and what has to be true before a draft is published, with
a stand-in for GitHub's command line tool; an engine with Direct3D 12's debug layer, which is not packed; what sign-mac.sh takes and how a repository without a signing team goes on. Of release.yml: every action is GitHub's own at a
full commit, one job has the secrets and cannot write, another one writes and builds nothing, the order is build, sign, draft, public, and a rehearsal comes to no
job that writes. Exit 1 with each finding."""
import contextlib
import inspect
import io
import json
import os
import pathlib
import re
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import one_time_key  # noqa: E402
import release_archive as release  # noqa: E402
import test_git  # noqa: E402
from test_temp import temp_dir  # noqa: E402

os.environ.pop("GITHUB_SHA", None)  # the commit of a CI run is not the one of a repository made here

VERSION = "0.2.0"  # apart from the name, which the check of names would take for a ticket
findings: list[str] = []


def check(what, ok):
    if not ok:
        findings.append(what)


def refusal(what, part, call, *arguments, **named):
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            call(*arguments, **named)
        findings.append(f"{what}: taken")
    except release.Stop as stop:
        check(f"{what}: refused with \"{stop}\"", part in str(stop))


def tags(root):
    def git(*arguments):
        return subprocess.run(["git", "-C", root, "-c", "user.name=t", "-c", "user.email=t@example.com", *arguments], check=True, capture_output=True, text=True).stdout.strip()

    def commit(name):
        (root / name).write_text(name)
        git("add", "-A")
        git("commit", "-q", "-m", name)
    git("init", "-q", "-b", "main")
    (root / "docs/releases").mkdir(parents=True)
    (root / "docs/releases/0.2.0.md").write_text("What is new.\n")
    commit("one")
    git("update-ref", "refs/remotes/origin/main", "HEAD")
    git("tag", "v0.1.0")
    git("tag", "-a", "v0.2.0", "-m", "x")
    git("tag", "-a", "v0.2.1", "-m", "x")
    release.ROOT = root
    with contextlib.redirect_stdout(io.StringIO()) as said:
        release.plan("v0.2.0")
        release.plan("refs/tags/v0.2.0")
    check("the plan prints the version alone", said.getvalue() == "version=0.2.0\n" * 2)
    for name in ("0.2.0", "v0.2", "v0.2.0-rc.1", "v0.02.0", "v0.2.0+1", "main", "refs/tags/main", "refs/tags/refs/heads/main", "refs/heads/side"):
        refusal(f"the tag {name}", "names no release", release.plan, name)
    refusal("a lightweight tag", "no annotated tag", release.plan, "v0.1.0")
    refusal("a tag without a text", "docs/releases/0.2.1.md", release.plan, "v0.2.1")
    refusal("a build of a version that is none", "names no release", release.build, root / "out", "0.2")

    for what in ("HEAD", "refs/tags/v0.2.0"):
        os.environ["GITHUB_SHA"] = git("rev-parse", what)
        with contextlib.redirect_stdout(io.StringIO()) as said:
            release.plan("v0.2.0")
        check(f"a run started with {what} is taken", said.getvalue() == "version=0.2.0\n")
    commit("moved")
    git("update-ref", "refs/remotes/origin/main", "HEAD")
    git("tag", "-f", "-a", "v0.2.0", "-m", "x")
    for name, call in (("plan", lambda: release.plan("v0.2.0")), ("a rehearsal", lambda: release.plan("refs/heads/main")), ("build", lambda: release.build(root / "out")), ("collect", lambda: release.collect(root, "v0.2.0", "o/r"))):
        refusal(f"{name} after the tag was moved", "was started with commit", call)
    os.environ["GITHUB_SHA"] = "1" * 40
    refusal("a run of a commit nobody has", "was started with commit", release.plan, "v0.2.0")
    del os.environ["GITHUB_SHA"]
    needs, release.ROOM = release.ROOM, {system: 10**9 for system in release.ROOM}
    refusal("a build without room on the disk", "make room", release.build, root / "out")
    release.ROOM = needs
    git("checkout", "-q", "-b", "side")
    (root / "docs/releases/0.3.0.md").write_text("x\n")
    commit("two")
    git("tag", "-a", "v0.3.0", "-m", "x")
    refusal("a tag beside main", "not on main", release.plan, "v0.3.0")
    refusal("another checkout than the tag's", "is not the commit", release.plan, "v0.2.0")


def rehearsal(work):
    """the version of a run on main, which has no tag"""
    texts = work / "texts/docs/releases"
    texts.mkdir(parents=True)
    release.ROOT = work / "texts"
    refusal("a rehearsal of a tree without a text", "which names the version of a rehearsal", release.plan, "refs/heads/main")
    for name in ("0.2.0", "0.10.0", "0.9.0", "notes"):
        (texts / f"{name}.md").write_text("Text.\n")
    with contextlib.redirect_stdout(io.StringIO()) as said:
        release.plan("refs/heads/main")
    check("a rehearsal on main has the version of the newest text", said.getvalue() == "version=0.10.0\n")


def own_keys(file):
    """the lines of four keys of this run alone, whose private halves nobody keeps"""
    lines = [f"{name}={one_time_key.public_key(one_time_key.new_seed()).hex()}" for name in release.KEYS]
    file.write_text("\n".join(lines) + "\n")
    return lines


def keys(work):
    release.KEY_FILE = HERE / "release-keys.txt"
    lines = [line.split("=")[0] for line in release.KEY_FILE.read_text().splitlines() if not line.startswith("#")]
    check("the tree has one line for each public key", lines == list(release.KEYS))
    if "=none" in release.KEY_FILE.read_text():
        refusal("a tree without the keys", "holds no public key for JAGE_EXPORT_PUBLIC_KEY", release.public_keys)
    else:
        check("the tree's public keys are complete", len(release.public_keys()) == 4)
    release.KEY_FILE = work / "keys.txt"
    good = own_keys(release.KEY_FILE)
    check("four keys are taken", len(release.public_keys()) == 4)
    for what, lines in (("a missing key", good[:3]), ("one key twice", good[:3] + [release.KEYS[3] + good[0][good[0].index("="):]]), ("a key too short", good[:3] + [f"{release.KEYS[3]}=12"]),
                        ("a line too many", good + ["MORE=" + "9" * 64])):
        release.KEY_FILE.write_text("# keys\n" + "\n".join(lines) + "\n")
        refusal(what, "four different public keys", release.public_keys)
    own_keys(release.KEY_FILE)


def drafts(work):
    files = work / "files"
    files.mkdir()
    names = [f"JAGE-{VERSION}-{ending}" for ending in (*release.ENDINGS, *release.PLAYER_ENDINGS)]
    for name in names:
        (files / name).write_text(name)
        release.write_checksum(files / name)
    rows = {name: release.sha256(files / name) for name in names}
    refusal("an incomplete set", "not complete", release.checksums, files, "0.2.0", (*release.ENDINGS, *release.PLAYER_ENDINGS[:2]))
    checksum = files / (names[0] + ".sha256")
    was = checksum.read_text()
    checksum.write_text("0" * 64 + was[64:])
    refusal("a file that is not the one of its checksum", "is not the file", release.collect, files, "v0.2.0", "o/r")
    checksum.write_text(was)
    with contextlib.redirect_stdout(io.StringIO()):
        release.collect(files, "v0.2.0", "o/r")
    check("SHA256SUMS has one row for each archive", (files / "SHA256SUMS").read_text() == "".join(f"{rows[n]}  {n}\n" for n in sorted(names)))
    notes = (work / "notes.md").read_text()
    check("the text is the tag's, with the way to check a file, and knows one Mac file", notes.startswith("What is new.\n") and "--repo o/r --bundle attestation.json" in notes
          and "The same run signed the Mac app" in notes and "not signed" not in notes)

    # GitHub's command line tool: what it answers and what it is asked
    asked, there = [], [None]

    def said(*command, **_):
        return (1, "", "release not found") if there[0] is None else (0, json.dumps(there[0]), "")

    def run(*command, **_):
        asked.append([str(c) for c in command])
        if "--draft=false" in asked[-1]:
            there[0]["isDraft"] = refused[0]
    refused = [False]
    release.said, release.run = said, run
    (work / "bundle.json").write_text("{}")

    def put():
        asked.clear()
        with contextlib.redirect_stdout(io.StringIO()):
            release.draft(files, "v0.2.0", work / "bundle.json", "o/r")
        return [c[2] for c in asked]
    check("the first run makes a draft of the tag that is there", put() == ["create", "upload"] and {"--draft", "--verify-tag"} <= set(asked[0]))
    check("the draft gets the archives, the list and the statement", sorted(pathlib.Path(c).name for c in asked[-1][6:]) ==
          sorted(names + ["SHA256SUMS", "attestation.json"]))
    there[0] = None
    refusal("a tag without a draft", "no draft to publish", release.publish, files, "v0.2.0", "o/r")
    held = {name: f"sha256:{release.sha256(files / name)}" for name in names + ["SHA256SUMS", "attestation.json"]}

    def publish(change=(), **named):
        there[0] = {"isDraft": True, "assets": [{"name": name, "digest": digest} for name, digest in {**held, **dict(change)}.items() if digest != "gone"], **named}
        asked.clear()
        with contextlib.redirect_stdout(io.StringIO()):
            release.publish(files, "v0.2.0", "o/r")
    publish()
    check("a draft that holds what the run made is published, and its tag has to be there",
          [c[1:3] for c in asked] == [["release", "edit"]] and {"--draft=false", "--verify-tag"} <= set(asked[0]) and asked[0][asked[0].index("--tag") + 1] == "v0.2.0")
    for what, name, digest in (("a draft with another file under a name", names[0], "sha256:" + "0" * 64), ("a draft that lacks a file", names[1], "gone"), ("a file GitHub has no checksum of", names[2], None),
                               ("a draft with one file more", f"JAGE-{VERSION}-macos-unsigned.zip", "sha256:" + "1" * 64), ("a draft with another list", "SHA256SUMS", "sha256:" + "2" * 64),
                               ("a draft without the statement", "attestation.json", "gone")):
        refusal(what, f"what GitHub holds of it is not what this run made: {name}", publish, {name: digest})
        check(f"{what} is not published", not asked)
    (files / "more.zip").write_text("x")
    refusal("a file the list does not name", "stays a draft", publish)
    (files / "more.zip").unlink()
    refused[0] = True
    refusal("a draft GitHub left a draft", "still a draft", publish)
    refused[0] = False
    refusal("a release that is public already", "no draft to publish", publish, isDraft=False)
    check("and it was not edited", not asked)
    there[0] = {"isDraft": True, "assets": [{"name": f"JAGE-{VERSION}-macos.zip"}, {"name": "SHA256SUMS"}]}
    check("a second run replaces every file of the draft", put() == ["edit", "delete-asset", "delete-asset", "upload"] and "--draft" in asked[0])
    there[0]["isDraft"] = False
    asked.clear()
    refusal("a published release", "keeps its files", release.draft, files, "v0.2.0", work / "bundle.json", "o/r")
    check("and nothing was asked of it", not asked)

    files = work / "without-mac" / "files"
    files.mkdir(parents=True)
    for name in (n for n in names if "macos" not in n):
        (files / name).write_text(name)
        release.write_checksum(files / name)
    refusal("a missing Mac archive", "not complete", release.collect, files, "v0.2.0", "o/r")
    with contextlib.redirect_stdout(io.StringIO()):
        release.collect(files, "v0.2.0", "o/r", with_mac=False)
    notes = (files.parent / "notes.md").read_text()
    check("a draft without the Mac archive says where that one is built", "SilentFuture's own Mac" in notes and "not signed" not in notes and len((files / "SHA256SUMS").read_text().splitlines()) == 5)
    (files / "SHA256SUMS").unlink()
    unsigned = files / f"JAGE-{VERSION}-{release.UNSIGNED}"
    unsigned.write_text("unsigned")
    release.write_checksum(unsigned)
    with contextlib.redirect_stdout(io.StringIO()):
        release.collect(files, "v0.2.0", "o/r")
    check("the release of a repository without a signing team holds the unsigned archive under that name and says so",
          f"  {unsigned.name}\n" in (files / "SHA256SUMS").read_text() and "is not signed" in (files.parent / "notes.md").read_text())
    (files / "SHA256SUMS").unlink()
    (files / f"JAGE-{VERSION}-macos.zip").write_text("signed")
    release.write_checksum(files / f"JAGE-{VERSION}-macos.zip")
    refusal("the signed and the unsigned Mac archive side by side", "something else lies beside them", release.collect, files, "v0.2.0", "o/r")


def players(work):
    """the players of a release: each engine names the same bytes, and a player of another system or preset is not built"""
    refusal("a player this system does not build", "is no player this system builds", release.player, work / "out", "ios-arm64" if release.SYSTEM == "linux" else "android-arm64" if release.MACOS else "web-wasm", "0.2.0")
    rows = {}

    def put(name):
        folder = work / name
        folder.mkdir()
        for ending in release.PLAYER_ENDINGS:
            file = folder / f"JAGE-{VERSION}-{ending}"
            file.write_text(ending)
            rows[file.name] = f"{release.sha256(file)}  {file.name}\n"
            for system in ("linux", "macos", "windows"):
                (folder / f"{file.name}.{system}.sha256").write_text(rows[file.name])
        return folder

    def compare(folder, **named):
        with contextlib.redirect_stdout(io.StringIO()):
            release.same_players(folder, VERSION, **named)
    folder = put("players")
    compare(folder)
    check("the players go on with one checksum each", {p.name: p.read_text() for p in (folder / "files").glob("*.sha256")} == {f"{name}.sha256": row for name, row in rows.items()}
          and len(list((folder / "files").iterdir())) == 2 * len(rows))
    first = f"JAGE-{VERSION}-{release.PLAYER_ENDINGS[0]}"
    other, lacks = put("players-other"), put("players-lacks")
    (other / f"{first}.windows.sha256").write_text("0" * 64 + rows[first][64:])
    refusal("an engine that names other bytes", "the engine for windows names other bytes", release.same_players, other, VERSION)
    (lacks / f"{first}.macos.sha256").rename(work / "away")
    refusal("an engine that names no player", "the engine for macos has not named", release.same_players, lacks, VERSION)
    compare(put("players-without-mac"), with_mac=False)
    (work / "tars").mkdir()
    refusal("an engine without its players", "does not hold the players", release.add_players, "jage", work, work / "tars", work / "made", VERSION, work, None)


def jobs_of(text):
    """{name: text} of the jobs of a workflow"""
    return {job.split(":", 1)[0]: job for job in re.split(r"(?m)^  (?=[a-z]+:$)", text[text.index("\njobs:\n"):])[1:]}


def debug_layer(work):
    """an engine with Direct3D 12's debug layer, or one that is not looked through, is not packed"""
    clean, planted = work / "clean-engine", work / "planted-engine"
    for folder in (clean, planted):
        (folder / "player/runtime/D3D12").mkdir(parents=True)
        (folder / "player/runtime/D3D12/D3D12Core.dll").write_bytes(b"x")
    (planted / "player/runtime/D3D12/d3d12SDKLayers.dll").write_bytes(b"x")
    release.without_layer(clean)
    refusal("an engine with the debug layer", "player/runtime/D3D12/d3d12SDKLayers.dll: the debug layer never ships", release.without_layer, planted)
    here, release.HERE = release.HERE, work
    refusal("an engine without the check", "check_windows_build.py", release.without_layer, clean)
    release.HERE = here
    steps = inspect.getsource(release.build)
    check("the engine is looked through before it is packed", 0 < steps.find("add_shaders(") < steps.find("\n    without_layer(install)\n") < steps.find('"engine", "pack"'))


def steps_of(job):
    return re.split(r"(?m)^      - ", job)[1:]


def workflow(text, may_write=("draft",), secrets_in=None):
    """what a public workflow keeps: GitHub's own actions at full commits, writing in the named jobs alone, no secret outside the one job named for them"""
    said = []
    for line in text.splitlines():
        if (used := re.search(r"\buses:\s*(\S.*)", line)) and not re.fullmatch(r"actions/[a-z-]+(/[a-z-]+)?@[0-9a-f]{40} # v\d+\.\d+\.\d+", used[1]):
            said.append(f"an action that is not GitHub's own at a full commit with its version: {used[1]}")
        if secrets_in is None and re.search(r"\bsecrets\b", line):
            said.append(f"a secret: {line.strip()}")
    jobs = jobs_of(text)
    head = text[:text.index("\njobs:\n")]
    if "permissions:\n  contents: read\n" not in head or "write" in re.sub(r"(?m)^#.*", "", head):
        said.append("the workflow's own permission is more than reading")
    writing = [name for name, job in jobs.items() if ": write" in job]
    if writing != list(may_write):
        said.append(f"the jobs that may write are {writing}, not {list(may_write)}")
    if secrets_in is not None:
        holders = [name for name, job in jobs.items() if "secrets." in job]
        if holders != [secrets_in] or "secrets." in head:
            said.append(f"another job than {secrets_in} has a secret")
        elif sum("secrets." in step for step in steps_of(jobs[secrets_in])) != 1:
            said.append(f"more than one step of {secrets_in} has a secret")
        if [name for name, job in jobs.items() if "\n    environment: release-signing\n" in job] != [secrets_in]:
            said.append(f"not {secrets_in} alone runs in the environment release-signing")
    for name, job in jobs.items():
        if name in may_write and re.search(r"release_archive\.py (build|start|walk)|cmake", job):
            said.append("the job that may write builds or starts something")
        if "timeout-minutes:" not in job:
            said.append(f"the job {name} has no time limit")
    for line in re.findall(r"(?m)^.*\bpip install\b.*$", text):
        if "--require-hashes" not in line:
            said.append(f"a package of PyPI without its hash: {line.strip()}")
    if "persist-credentials: false" not in text:
        said.append("the checkout leaves its login behind")
    return said


def order(text):
    """release.yml: players, engines, sign, draft, public, in this order, and a rehearsal writes nothing"""
    said, jobs = [], jobs_of(text)
    if missing := {"plan", "android", "ios", "linux", "macos", "sign", "windows", "players", "draft"} - set(jobs):
        return [f"there is no job {', '.join(sorted(missing))}"]
    needs = {name: set(re.findall(r"[a-z]+", found[1])) if (found := re.search(r"(?m)^    needs: (.*)$", job)) else set() for name, job in jobs.items()}
    for name, before in (("android", {"plan"}), ("ios", {"plan"}), *((system, {"plan", "android", "ios"}) for system in ("linux", "macos", "windows")), ("sign", {"macos"}),
                         ("players", {"linux", "macos", "windows"}), ("draft", {"linux", "macos", "sign", "windows", "players"})):
        if not before <= needs.get(name, set()):
            said.append(f"the job {name} does not wait for {', '.join(sorted(before - needs.get(name, set())))}")
    if len(re.findall(r"""release_archive\.py build out (?:"\$RELEASE_VERSION"|%RELEASE_VERSION%) --players runtimes""", text)) != 3:
        said.append("not every system builds the version of the plan with the players")
    built = sorted(preset for name in ("android", "ios") for preset in re.findall(r"[a-z]+-arm\d+", re.search(r"(?m)^        preset: (.*)$", jobs[name])[1]))
    if built != sorted(release.PLAYERS):
        said.append(f"the players are built for {built}, and the engines want {sorted(release.PLAYERS)}")
    runs = re.findall(r"(?m)^\s+(?:- )?run: (.*)$", jobs["sign"])
    if runs != ['.github/sign-mac.sh "$RELEASE_VERSION" mac']:
        said.append(f"the job with the secrets runs something else than the signature: {runs}")
    if [name for name, job in jobs.items() if "          name: archive-" in job] != ["linux", "sign", "windows", "players"] or "          pattern: archive-*\n" not in jobs["draft"]:
        said.append("the release does not take the Mac archive of the job sign")
    for name, job in jobs.items():
        condition = re.search(r"(?m)^    if: (.*)$", job)
        if ": write" in job and not (condition and " && startsWith(github.ref, 'refs/tags/') && " in condition[1]):
            said.append(f"the job {name}, which may write, also runs without a tag")
    steps = steps_of(jobs["draft"])
    places = [[i for i, step in enumerate(steps) if part in step] for part in ("release_archive.py collect", "actions/attest@", "release_archive.py draft", "release_archive.py publish")]
    if [len(place) for place in places] != [1] * 4 or places != sorted(places) or places[-1] != [len(steps) - 1]:
        said.append("the last steps are not list, statement, draft and public, in this order")
    elif "\n        if: needs.sign.result == 'success'\n" not in steps[-1]:
        said.append("a release without the Mac archive gets public")
    if not re.search(r"(?m)^run-name: \$\{\{ github\.ref == 'refs/heads/main' && '[^']*[Rr]ehearsal[^']*' \|\| ", text):
        said.append("the name of the run does not say whether it is a rehearsal")
    return said


def signing(work, script):
    """what sign-mac.sh takes before it asks Apple, and how it goes on without a team"""
    if os.name == "nt":
        return
    unsigned = f"JAGE-{VERSION}-macos-unsigned.zip"
    values = {name: "value" for name in ("MACOS_CERTIFICATE_P12", "MACOS_CERTIFICATE_PASSWORD", "AC_API_KEY_P8", "AC_API_KEY_ID", "AC_API_ISSUER_ID")}
    clean = {name: value for name, value in os.environ.items() if name not in {*values, "APPLE_TEAM"}}

    def step(name, version="0.2.0", change=None, **env):
        folder = work / f"mac-{name}"
        folder.mkdir()
        (folder / unsigned).write_text("unsigned")
        release.write_checksum(folder / unsigned)
        if change:
            change(folder)
        return folder, subprocess.run(["bash", script, version, folder], env=dict(clean, RUNNER_TEMP=str(work), **env), capture_output=True, text=True)

    folder, ended = step("fork")
    made = {p.name: p.read_text() for p in (folder / "signed").glob("*")}
    check(f"without a team the archive goes on under its unsigned name, and the run says so ({ended.stderr.strip()[-160:]})", ended.returncode == 0 and "::warning::" in ended.stdout
          and made == {unsigned: "unsigned", f"{unsigned}.sha256": f"{release.sha256(folder / unsigned)}  {unsigned}\n"})
    for what, words, named in (("a version with more in it", "the version is", {"version": "0.2.0; true"}), ("a folder without the archive", "holds no", {"change": lambda f: (f / unsigned).rename(f / "other.zip")}),
                               ("a damaged archive", "is not the file its checksum", {"change": lambda f: (f / unsigned).write_text("x")}),
                               ("secrets without a team", "no variable APPLE_TEAM says", values), ("a team that is none", "ten characters", {"APPLE_TEAM": "team", **values}),
                               ("a team without a secret", "has no secret AC_API_KEY_ID", {"APPLE_TEAM": "ABCDE12345", **values, "AC_API_KEY_ID": ""})):
        folder, ended = step(what.replace(" ", "-"), **named)
        check(f"{what} is refused with its reason ({ended.returncode}: {ended.stderr.strip()[-160:]})", ended.returncode == 1 and words in ended.stderr and not list(folder.glob("signed/*")))


def toolchain(work, folder):
    """the image of the Linux engine: pinned base, compiler and CMake, and a compiler of another version ends it (stand-ins for the network and apt)"""
    check("the base image is pinned by its digest", re.search(r"(?m)^FROM \S+@sha256:[0-9a-f]{64}$", (folder / "Dockerfile").read_text()))
    wheels = (folder / "cmake.txt").read_text()
    check("cmake.txt names one version and the wheels of Linux and Windows by hash", len(re.findall(r"(?m)^\w+==[\d.]+ ", wheels)) == 1 and len(re.findall(r"--hash=sha256:[0-9a-f]{64}\b", wheels)) == 2)
    if os.name == "nt":
        return
    tries = [folder / "tries.sh", "sh", "-c", 'echo x >> "$0"; [ "$(grep -c x "$0")" -ge "$1" ]', work / "tries"]
    for needed, code, count in (("3", 0, 3), ("9", 1, 3)):
        (work / "tries").write_text("")
        ended = subprocess.run([*tries, needed], env=dict(os.environ, JAGE_TRIES_PAUSE="0"), capture_output=True).returncode
        check(f"a download that needs {needed} tries ends with {code} after {count}", (ended, (work / "tries").read_text().count("x")) == (code, count))


def main():
    with test_git.isolated_git(), temp_dir("release-archive") as name:
        work = pathlib.Path(name).resolve()
        keys(work)
        root = release.ROOT
        rehearsal(work)
        (work / "tree").mkdir()
        tags(work / "tree")
        debug_layer(work)
        players(work)
        drafts(work)  # leaves stand-ins for the programs it calls
        toolchain(work, HERE / "steam-runtime")
        signing(work, root / ".github/sign-mac.sh")
    file = root / ".github/workflows/release.yml"
    text = file.read_text(encoding="utf-8")
    findings.extend(f"{file.name}: {f}" for f in workflow(text, secrets_in="sign") + order(text))
    check("the Windows compiler comes at one version, checked by its hash", re.search(r"clang\+llvm-\d+\.\d+\.\d+-x86_64-pc-windows-msvc\n(?s:.*?)\b[0-9a-f]{64}  llvm\.tar\.zst\" \| sha256sum -c -\n", text))
    check("each system starts its engine, and no job makes a project or a game", len(re.findall(r"release_archive\.py start out", text)) == 3 and "walk" not in text)
    for name in ("build.yml", "full-test.yml"):
        findings.extend(f"{name}: {f}" for f in workflow(file.with_name(name).read_text(encoding="utf-8"), ()))
    environment, upload = "    environment: release-signing\n", "        with:\n          name: archive-macos\n"
    publish = "      # the last step" + text.split("      # the last step")[1]
    tag_alone = "startsWith(github.ref, 'refs/tags/') &&"
    for what, words, changed in (
            ("a moving tag", "not GitHub's own", re.sub(r"checkout@\S+ # \S+", "checkout@v7", text)),
            ("another owner", "not GitHub's own", text.replace("actions/attest@", "somebody/attest@")),
            ("a job that writes", "may write are ['linux', 'draft']", text.replace("  linux:\n", "  linux:\n    permissions:\n      contents: write\n")),
            ("a secret in another job", "another job than sign has a secret", text.replace("github.token", "secrets.TOKEN", 1)),
            ("a secret in a second step", "more than one step", text.replace(upload, f"        env:\n          TOKEN: ${{{{ secrets.TOKEN }}}}\n{upload}")),
            ("secrets outside the environment", "not sign alone", text.replace(environment, "")),
            ("the environment of a second job", "not sign alone", text.replace("    timeout-minutes: 30\n", f"    timeout-minutes: 30\n{environment}")),
            ("the job with the secrets that may write", "may write are ['sign', 'draft']", text.replace(environment, f"{environment}    permissions:\n      contents: write\n")),
            ("the job that writes and builds", "builds or starts something", text.replace("release_archive.py collect", "release_archive.py build")),
            ("a package without its hash", "without its hash", text.replace(" --require-hashes", "")),
            ("a missing job", "there is no job sign", text.replace("\n  sign:\n", "\n  seal:\n")),
            ("a signature before the build", "sign does not wait for macos", text.replace("needs: [plan, macos]", "needs: plan")),
            ("a draft before the signature", "draft does not wait for sign", text.replace("macos, sign, windows, players]", "macos, windows, players]")),
            ("an engine before the players", "linux does not wait for android, ios", text.replace("  linux:\n    needs: [plan, android, ios]", "  linux:\n    needs: plan")),
            ("a release without its players compared", "draft does not wait for players", text.replace("sign, windows, players]", "sign, windows]")),
            ("a player nobody builds", "the players are built for", text.replace("[android-arm64, android-arm32]", "[android-arm64]")),
            ("a build of another version", "not every system builds", text.replace('build out "$RELEASE_VERSION"', "build out", 1)),
            ("the job with the secrets that starts something", "something else than the signature", text.replace("run: .github/sign-mac.sh", "run: out/jage; .github/sign-mac.sh")),
            ("the unsigned archive in the release", "the Mac archive of the job sign", text.replace("name: unsigned-macos", "name: archive-macos-unsigned")),
            ("a rehearsal that writes", "also runs without a tag", text.replace(f"{tag_alone} ", "")),
            ("a rehearsal that may write", "also runs without a tag", text.replace(tag_alone, f"({tag_alone[:-3]} || true) &&")),
            ("a release that is public before its statement", "in this order", text.replace(publish, "").replace("      - name: statement", publish + "\n      - name: statement")),
            ("a draft nobody publishes", "in this order", text.replace(publish, "")),
            ("a step after the last one", "in this order", text + "      - run: true\n"),
            ("a release without the Mac archive", "without the Mac archive gets public", text.replace("        if: needs.sign.result == 'success'\n", "")),
            ("a run without a name", "the name of the run", text.replace("run-name:", "# run-name:"))):
        said = workflow(changed, secrets_in="sign") + order(changed)
        check(f"the check of release.yml sees {what}: {said}", any(words in finding for finding in said))
    for finding in findings:
        print(f"release archive: {finding}", file=sys.stderr)
    print(f"release archive: {len(findings)} findings")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
