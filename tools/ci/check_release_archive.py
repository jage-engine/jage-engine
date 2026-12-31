#!/usr/bin/env python3
"""The release workflow and the steps of release_archive.py that need no build (manual 01, "How a release is made"): which tags make a release, the public keys, the
checksums and text of a draft, a second run on a draft and on a published release, with a stand-in for GitHub's command line tool; and of release.yml that every action
is GitHub's own at a full commit, that one job may write and it builds nothing, and that no secret is named. Exit 1 with each finding."""
import contextlib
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
    check("the plan prints the version alone", said.getvalue() == "version=0.2.0\n")
    for name in ("0.2.0", "v0.2", "v0.2.0-rc.1", "v0.02.0", "v0.2.0+1", "main"):
        refusal(f"the tag {name}", "names no release", release.plan, name)
    refusal("a lightweight tag", "no annotated tag", release.plan, "v0.1.0")
    refusal("a tag without a text", "docs/releases/0.2.1.md", release.plan, "v0.2.1")
    for what in ("HEAD", "refs/tags/v0.2.0"):
        os.environ["GITHUB_SHA"] = git("rev-parse", what)
        with contextlib.redirect_stdout(io.StringIO()) as said:
            release.plan("v0.2.0")
        check(f"a run started with {what} is taken", said.getvalue() == "version=0.2.0\n")
    commit("moved")
    git("update-ref", "refs/remotes/origin/main", "HEAD")
    git("tag", "-f", "-a", "v0.2.0", "-m", "x")
    for name, call in (("plan", lambda: release.plan("v0.2.0")), ("build", lambda: release.build(root / "out")), ("collect", lambda: release.collect(root, "v0.2.0", "o/r"))):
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
    names = [f"JAGE-{VERSION}-{ending}" for ending in release.ENDINGS]
    for name in names:
        (files / name).write_text(name)
        release.write_checksum(files / name)
    rows = {name: release.sha256(files / name) for name in names}
    refusal("an incomplete set", "not complete", release.checksums, files, "0.2.0", release.ENDINGS[:2])
    checksum = files / (names[0] + ".sha256")
    was = checksum.read_text()
    checksum.write_text("0" * 64 + was[64:])
    refusal("a file that is not the one of its checksum", "is not the file", release.checksums, files, "0.2.0")
    checksum.write_text(was)
    with contextlib.redirect_stdout(io.StringIO()):
        release.collect(files, "v0.2.0", "o/r")
    check("SHA256SUMS has one row for each archive", (files / "SHA256SUMS").read_text() == "".join(f"{rows[n]}  {n}\n" for n in sorted(names)))
    notes = (work / "notes.md").read_text()
    check("the text is the tag's, with the way to check a file and the unsigned Mac file's checksum",
          notes.startswith("What is new.\n") and "--repo o/r --bundle attestation.json" in notes and rows[f"JAGE-{VERSION}-macos-unsigned.zip"] in notes)

    # GitHub's command line tool: what it answers and what it is asked
    asked, there = [], [None]

    def said(*command, **_):
        return (1, "", "release not found") if there[0] is None else (0, json.dumps(there[0]), "")
    release.said, release.run = said, lambda *command, **_: asked.append([str(c) for c in command])
    (work / "bundle.json").write_text("{}")

    def put():
        asked.clear()
        with contextlib.redirect_stdout(io.StringIO()):
            release.draft(files, "v0.2.0", work / "bundle.json", "o/r")
        return [c[2] for c in asked]
    check("the first run makes a draft of the tag that is there", put() == ["create", "upload"] and {"--draft", "--verify-tag"} <= set(asked[0]))
    check("the draft gets the archives, the list and the statement", sorted(pathlib.Path(c).name for c in asked[-1][6:]) ==
          sorted(names + ["SHA256SUMS", "attestation.json"]))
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
    check("a draft without the Mac archive says where that one is built", "SilentFuture's own Mac" in notes and "unsigned" not in notes and len((files / "SHA256SUMS").read_text().splitlines()) == 2)


def workflow(text, may_write=("draft",)):
    """what a public workflow keeps: GitHub's own actions at full commits, writing in the named job alone, no secret"""
    said = []
    lines = text.splitlines()
    for line in lines:
        if (used := re.search(r"\buses:\s*(\S.*)", line)) and not re.fullmatch(r"actions/[a-z-]+@[0-9a-f]{40} # v\d+\.\d+\.\d+", used[1]):
            said.append(f"an action that is not GitHub's own at a full commit with its version: {used[1]}")
        if re.search(r"\bsecrets\b", line):
            said.append(f"a secret: {line.strip()}")
    jobs = re.split(r"(?m)^  (?=[a-z]+:$)", text[text.index("\njobs:\n"):])[1:]
    head = text[:text.index("\njobs:\n")]
    if "permissions:\n  contents: read\n" not in head or "write" in re.sub(r"(?m)^#.*", "", head):
        said.append("the workflow's own permission is more than reading")
    writing = [job.split(":", 1)[0] for job in jobs if ": write" in job]
    if writing != list(may_write):
        said.append(f"the jobs that may write are {writing}, not {list(may_write)}")
    for job in jobs:
        name = job.split(":", 1)[0]
        if name == "draft" and re.search(r"release_archive\.py (build|start|walk)|cmake", job):
            said.append("the job that may write builds or starts something")
        if "timeout-minutes:" not in job:
            said.append(f"the job {name} has no time limit")
    for line in re.findall(r"(?m)^.*\bpip install\b.*$", text):
        if "--require-hashes" not in line:
            said.append(f"a package of PyPI without its hash: {line.strip()}")
    if "persist-credentials: false" not in text:
        said.append("the checkout leaves its login behind")
    return said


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
        (work / "tree").mkdir()
        tags(work / "tree")
        drafts(work)
        toolchain(work, HERE / "steam-runtime")
    file = next(p for p in (root / "tools/open/public/.github/workflows/release.yml", root / ".github/workflows/release.yml") if p.is_file())
    text = file.read_text(encoding="utf-8")
    findings.extend(f"{file.name}: {f}" for f in workflow(text))
    check("the Windows compiler comes at one version, checked by its hash", re.search(r"clang\+llvm-\d+\.\d+\.\d+-x86_64-pc-windows-msvc\n(?s:.*?)\b[0-9a-f]{64}  llvm\.tar\.zst\" \| sha256sum -c -\n", text))
    check("each system starts its engine, and no job makes a project or a game", len(re.findall(r"release_archive\.py start out", text)) == 3 and "walk" not in text)
    by_hand = file.with_name("build.yml").read_text(encoding="utf-8")
    check("the tests that build whole games run only by hand", "schedule" not in by_hand and "    if: github.event_name == 'workflow_dispatch'\n" in by_hand.split("\n  drawing:\n")[1])
    findings.extend(f"build.yml: {f}" for f in workflow(file.with_name("build.yml").read_text(encoding="utf-8"), ()))
    for what, changed in (("a moving tag", re.sub(r"checkout@\S+ # \S+", "checkout@v7", text)), ("another owner", text.replace("actions/attest@", "somebody/attest@")),
                          ("a job that writes", text.replace("  linux:\n", "  linux:\n    permissions:\n      contents: write\n")), ("a secret", text.replace("github.token", "secrets.TOKEN")),
                          ("a package without its hash", text.replace(" --require-hashes", ""))):
        check(f"the check of release.yml sees {what}", workflow(changed))
    for finding in findings:
        print(f"release archive: {finding}", file=sys.stderr)
    print(f"release archive: {len(findings)} findings")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
