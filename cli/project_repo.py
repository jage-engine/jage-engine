"""cli.project_repo: templates/project-repo, what a game's repository copies (manual 39, "The game's CI", and 11, "Semantic diff as a pull request gate").
Usage: project_repo.py <jage>.

The workflows: every action by its commit, no right to write where a pull request's files are read, no file of the pull request where a right to write is.
The install script on Linux, against a release made here that a curl on PATH serves: the release project.json names is checked, unpacked and kept, a
changed byte is refused, and an engine that is no release ends with one sentence. The scene check in a git repository of a new game, and its comment
against a stand-in of the API."""
import http.server
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tarfile
import threading

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

root = pathlib.Path(__file__).resolve().parents[1]
repo = root / "templates" / "project-repo"
jage = os.path.abspath(sys.argv[1])
findings = []
env = {k: v for k, v in os.environ.items() if not k.startswith("GITHUB_")} | {"JAGE_BATCH": "1", "GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_NOSYSTEM": "1"}


def check(ok, what):
    if not ok:
        findings.append(what)
    return ok


def run(*args, cwd=None, **more):
    return subprocess.run([str(a) for a in args], cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace", env=env | more, timeout=600)


def workflows():
    flows = {p.name: p.read_text(encoding="utf-8") for p in (repo / ".github" / "workflows").iterdir()}
    check(sorted(flows) == ["jage.yml", "scene-diff-comment.yml", "scene-diff.yml"], f"the workflows are {sorted(flows)}")
    for name, text in flows.items():
        for used in re.findall(r"uses: (.*)", text):
            check(re.fullmatch(r"[\w./-]+@[0-9a-f]{40} # v\d+\.\d+\.\d+", used), f"{name} uses {used}, not a commit with its version behind it")
        for script in re.findall(r"tools/[\w.]+", text):
            check((repo / script).is_file(), f"{name} runs {script}, which is not in the folder")
        check("pull_request_target" not in text and "secrets." not in text, f"{name} gives a pull request a right or a secret")
        check(text.count("actions/checkout@") == text.count("persist-credentials: false"), f"{name} leaves the run's token in the checkout")
        writes = ": write" in text
        check(writes == (name == "scene-diff-comment.yml"), f"{name} {'may write' if writes else 'may not write'}")
    writer = flows.get("scene-diff-comment.yml", "")
    check("workflow_run:" in writer and "ref:" not in writer and "jage.sh" not in writer and "actions/cache" not in writer, "the workflow that may write takes more than the default branch and the report")
    check(f"workflows: [{flows.get('scene-diff.yml', '')[6:].splitlines()[0]}]" in writer, "the comment does not wait for the scene check by its name")


def installs(work):
    version, commit = "7.1.0", "a1b2c3d4e5f6"
    served, shims, home, runner = work / "served", work / "shims", work / "home", work / "runner"
    for folder in (served, shims, home, runner, work / "made/JAGE/engine/bin"):
        folder.mkdir(parents=True)
    # the release's jage opens a project that names its commit
    program = work / "made/JAGE/engine/bin/jage"
    program.write_text(f'#!/bin/sh\n[ "$1 $2" = "project status" ] || exit 2\ngrep -q \'"commit": "{commit}"\' "$4/project.json" && echo \'"allowed": true\' || echo \'"allowed": false\'\n')
    program.chmod(0o755)
    archive = served / f"JAGE-{version}-linux.tar.xz"
    with tarfile.open(archive, "w:xz") as tar:
        tar.add(work / "made/JAGE", "JAGE")
    sums = run("sha256sum", archive.name, cwd=served).stdout
    (served / "SHA256SUMS").write_text("0" * 64 + f"  JAGE-{version}-macos.zip\n" + sums)
    asked = work / "asked.txt"
    (shims / "curl").write_text(f"""#!/bin/bash
while [ $# -gt 1 ]; do [ "$1" != -o ] || to=$2; shift; done
echo "$1" >> "{asked}"
case $1 in
    https://github.com/jage-engine/jage-engine/releases/download/v{version}/*) cp "{served}/${{1##*/}}" "$to"; printf 200 ;;
    *) echo "Not Found" > "$to"; printf 404 ;;
esac
""")
    (shims / "curl").chmod(0o755)
    game = work / "game"
    (game / "tools").mkdir(parents=True)
    shutil.copyfile(repo / "tools/install_jage.sh", game / "tools/install_jage.sh")
    kept = home / ".cache/jage-release" / archive.name

    def install(engine, code, *args):
        asked.write_text("")
        for folder in runner.iterdir():
            shutil.rmtree(folder)
        (game / "project.json").write_text(json.dumps({"name": "Game", "settings": {"player": {"version": "1.0.0"}}, **({"engine": engine} if engine else {})}, indent=2))
        r = run("bash", game / "tools/install_jage.sh", *args, HOME=str(home), RUNNER_TEMP=str(runner), PATH=f"{shims}:{env['PATH']}",
                JAGE_USER_CACHE_DIR=str(home / "jage-cache"), JAGE_USER_DATA_DIR=str(home / "jage-data"))
        check(r.returncode == code, f"install_jage.sh {' '.join(args)} for {engine}: exit {r.returncode}, expected {code}\n{r.stdout}{r.stderr}")
        check(code == 0 or (r.stdout == "" and r.stderr.startswith("install_jage: ") and r.stderr.count("\n") == 1), f"the refusal of {engine} is not one sentence: {r.stdout}{r.stderr}")
        check(sorted(p.name for p in kept.parent.iterdir()) == ([kept.name] if kept.exists() else []) if kept.parent.exists() else True, "the script left a file beside the kept archive")
        return r, [line.rpartition("/")[2] for line in asked.read_text().splitlines()]

    release = {"version": version, "commit": commit, "revision": 1}
    r, files = install(release, 0, "--version")
    check(r.stdout == f"version={version}\n" and not files, f"--version printed {r.stdout!r} and asked for {files}")
    # a byte that changed on the way: nothing is unpacked or kept
    good = archive.read_bytes()
    archive.write_bytes(good[:200] + bytes([good[200] ^ 1]) + good[201:])
    r, _ = install(release, 1)
    check("is not the released one" in r.stderr and not kept.exists() and not list(runner.iterdir()), f"a changed archive: {r.stderr}")
    archive.write_bytes(good)
    r, files = install(release, 0)
    check(files == ["SHA256SUMS", archive.name] and os.access(pathlib.Path(r.stdout.strip()) / "jage", os.X_OK) and kept.read_bytes() == good, f"the install printed {r.stdout!r} and asked for {files}")
    r, files = install(release, 0)
    check(files == ["SHA256SUMS"], f"with the archive kept the script asked for {files}")
    # a kept archive that changed is not used
    kept.write_bytes(good[:200] + bytes([good[200] ^ 1]) + good[201:])
    r, files = install(release, 0)
    check(files == ["SHA256SUMS", archive.name] and kept.read_bytes() == good, f"a changed archive in the cache: asked for {files}")
    for engine, part in (({"version": "7.2.0-dev", "commit": commit}, "names JAGE 7.2.0-dev, which is no release"), (None, "names no engine"),
                         ({"version": "7.3.0"}, "has no release 7.3.0"), ({"version": version, "commit": "0123456789ab"}, "names another build of JAGE 7.1.0")):
        r, files = install(engine, 1)
        check(part in r.stderr and "jage project update" in r.stderr, f"the engine {engine}: {r.stderr}")
        check(bool(files) == ("no release 7.3.0" in part or "another build" in part), f"the engine {engine} asked for {files}")


class Api(http.server.BaseHTTPRequestHandler):
    """The pull requests and comments of one repository."""
    comments, pulls, calls = [], [], []

    def log_message(self, *args):
        pass

    def answer(self):
        length = int(self.headers.get("Content-Length") or 0)
        data = json.loads(self.rfile.read(length)) if length else None
        self.calls.append((self.command, self.path, self.headers.get("Authorization")))
        if self.command == "GET":
            result = self.pulls if "/pulls?" in self.path else self.comments
        elif self.command == "POST":
            self.comments.append({"id": 70 + len(self.comments), "user": {"type": "Bot"}, **data})
            result = self.comments[-1]
        else:
            result = next(c for c in self.comments if str(c["id"]) == self.path.rpartition("/")[2])
            result.update(data)
        body = json.dumps(result).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    do_GET = do_POST = do_PATCH = answer


def scene_check(work):
    gate = repo / "tools" / "scene_diff_gate.py"
    game = work / "Scenes"
    made = run(jage, "new", "Scenes", "--folder", game, "--template", "game")
    if not check(made.returncode == 0, f"jage new: {made.stdout}{made.stderr}"):
        return

    def commit(what):
        run("git", "add", "-A", cwd=game)
        done = run("git", "-c", "user.name=test", "-c", "user.email=test@example.com", "commit", "-q", "-m", what, cwd=game)
        check(done.returncode == 0, f"git commit: {done.stdout}{done.stderr}")
        return run("git", "rev-parse", "HEAD", cwd=game).stdout.strip()

    def report(base, head, code):
        r = run(sys.executable, gate, "report", "--base", base, "--head", head, "--jage", jage, "--out", work / "report.txt", cwd=game, GITHUB_STEP_SUMMARY=str(work / "summary.md"))
        check(r.returncode == code, f"scene_diff_gate.py report: exit {r.returncode}, expected {code}\n{r.stdout[-1500:]}{r.stderr[-1500:]}")
        return (work / "report.txt").read_text(encoding="utf-8") if (work / "report.txt").exists() else ""

    run("git", "init", "-q", cwd=game)
    base = commit("base")
    objects = game / "scenes/main/objects"
    cube = next(p for p in sorted(objects.iterdir()) if '"Spinner"' in p.read_text(encoding="utf-8"))
    cube.write_text(cube.read_text(encoding="utf-8").replace('"Cube"', '"Crate"'), encoding="utf-8")
    shutil.copytree(game / "scenes/main", game / "scenes/two words")
    copied = game / "scenes/two words/objects" / cube.name
    copied.write_text(copied.read_text(encoding="utf-8").replace('"Spinner"', '"Spinnr"'), encoding="utf-8")
    renamed = commit("renamed")
    text = report(base, renamed, 0)
    check("Crate" in text and "Components of the game's own code" in text and "Spinner" in text and "Does not open" not in text and text.count("names Spinnr: a mistake") == text.count("a mistake") == 1, f"a renamed object of a game with C#: {text}")
    check("scenes/two words\n----------------\nAdded." in text and "```text" in (work / "summary.md").read_text(encoding="utf-8"), f"an added scene and the summary: {text}")
    cube.write_text("{ broken", encoding="utf-8")
    text = report(renamed, commit("broken"), 1)
    check("Does not open cleanly:" in text and cube.name in text, f"a broken object file: {text}")

    Api.pulls[:] = [{"number": 6, "head": {"sha": "0" * 40}}, {"number": 7, "head": {"sha": renamed}}]
    # somebody else's comment stays as it is, whatever it begins with
    Api.comments[:] = [{"id": 5, "user": {"type": "User"}, "body": "<!-- jage-scene-diff --> mine"}]
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Api)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        event = work / "event.json"

        def comment(text, sha):
            event.write_text(json.dumps({"workflow_run": {"head_sha": sha, "head_branch": "a/b&state=all", "head_repository": {"owner": {"login": "somebody"}}}}))
            (work / "sent.txt").write_text(text, encoding="utf-8")
            r = run(sys.executable, gate, "comment", work / "sent.txt", GITHUB_EVENT_PATH=str(event), GITHUB_API_URL=f"http://127.0.0.1:{server.server_address[1]}", GITHUB_REPOSITORY="team/game",
                    TOKEN="stand-in", no_proxy="127.0.0.1")
            check(r.returncode == 0, f"scene_diff_gate.py comment: exit {r.returncode}\n{r.stdout}{r.stderr}")

        comment("first\n```\n@somebody ![](https://example.com/x.png)\n", renamed)
        check(Api.calls[0] == ("GET", "/repos/team/game/pulls?state=open&head=somebody%3Aa%2Fb%26state%3Dall", "Bearer stand-in"), f"the pull request was asked for as {Api.calls[0]}")
        check([c[:2] for c in Api.calls[1:]] == [("GET", "/repos/team/game/issues/7/comments?per_page=100"), ("POST", "/repos/team/game/issues/7/comments")], f"the first comment: {Api.calls[1:]}")
        check(Api.comments[-1]["body"].startswith("<!-- jage-scene-diff -->\n## Scene changes\n\n````text\nfirst\n```\n@somebody"), f"the report leaves its fence: {Api.comments[-1]['body']!r}")
        comment("x" * 70000, renamed)
        check(len(Api.comments) == 2 and Api.comments[0]["body"].endswith("mine") and "the rest is in the report" in Api.comments[1]["body"] and len(Api.comments[1]["body"]) < 65536, "the second report did not change the first comment alone")
        calls = len(Api.calls)
        comment("late", "1" * 40)
        check(len(Api.calls) == calls + 1, "a run of an older commit wrote a comment")
    finally:
        server.shutdown()


workflows()
with temp_dir("project-repo") as folder:
    place = pathlib.Path(folder)
    if sys.platform == "linux":
        installs(place / "install")
    else:
        print("cli.project_repo: the install script is for Linux, its part is left out here")
    scene_check(place)
for f in findings:
    print(f"cli.project_repo: {f}")
print(f"cli.project_repo: {len(findings)} findings")
sys.exit(1 if findings else 0)
