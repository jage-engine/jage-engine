#!/usr/bin/env python3
"""The scene check of a game's pull requests. Standard library only.

report   for every scene and prefab a pull request changes: `jage scene diff --git` between the merge base and the head, and
         `jage scene validate` on the head. Writes the report as text and into the run's summary. Exit 1 when a changed scene does
         not open cleanly.
comment  puts such a report on the pull request whose run ended, or changes the comment that is there. For a workflow_run event:
         it takes the report as text and the pull request from the event, never from the report."""
import argparse
import json
import os
import pathlib
import re
import subprocess
import sys
import urllib.parse
import urllib.request

MARKER = "<!-- jage-scene-diff -->"
LONGEST = 60000  # GitHub takes 65536 characters in a comment
# the engine alone does not know the components a game declares in C#, so these findings are no mistake of the scene
OWN_TYPE = re.compile(r" component (\S+) expected a registered component type: unknown (?:component|singleton)\b")


def run(*args):
    return subprocess.run(args, capture_output=True, text=True, encoding="utf-8", errors="replace")


def has_scene(ref, path):
    return run("git", "cat-file", "-e", f"{ref}:{path}/scene.json").returncode == 0


def changed_scenes(before, head):
    out = run("git", "diff", "--name-only", "--no-renames", "-z", before, head, "--", "scenes", "prefabs").stdout.split("\0")
    return sorted({"/".join(p.split("/")[:2]) for p in out if p.count("/") >= 2})


def validation(jage, name):
    """The findings of a scene, and the game's own component types among its objects."""
    check = run(jage, "scene", "validate", ".", name)
    lines = (check.stdout + check.stderr).splitlines()
    own = {m.group(1) for m in map(OWN_TYPE.search, lines) if m}
    issues = [line.strip() for line in lines if line.startswith("  issue ") and not OWN_TYPE.search(line)]
    if check.returncode != 0 and not issues and not own:
        issues = lines or [f"jage scene validate ended with exit code {check.returncode}"]
    return issues, sorted(own)


def scene_report(jage, before, head):
    lines, failed = [], False
    for path in changed_scenes(before, head):
        in_before, in_head = has_scene(before, path), has_scene(head, path)
        if not in_before and not in_head:
            continue
        lines += [path, "-" * len(path)]
        if not in_head:
            lines += ["Removed.", ""]
            continue
        if in_before:
            diff = run(jage, "scene", "diff", "--git", ".", before, head, path)
            failed |= diff.returncode != 0
            lines += [(diff.stdout + diff.stderr).rstrip()]
        else:
            lines += ["Added."]
        issues, own = validation(jage, pathlib.PurePosixPath(path).name)
        if issues:
            failed = True
            lines += ["", "Does not open cleanly:", *issues]
        lost = [name for name in own if run("git", "grep", "-qwF", "-e", name.rpartition(".")[2], head, "--", "*.cs").returncode != 0]
        if own:
            lines += ["", "Components of the game's own code, whose fields are not checked here: " + ", ".join(own)]
        if lost:
            lines += ["No C# file of this repository names " + ", ".join(lost) + ": a mistake, unless a package brings it."]
        lines += [""]
    return "\n".join(lines or ["No scene or prefab changed."]).rstrip() + "\n", failed


def fenced(report):
    """The report as it is: inside the fence no name in it is a link, a picture or a mention."""
    if len(report) > LONGEST:
        report = report[:LONGEST] + "\n... the rest is in the report of the run\n"
    fence = "`" * max([3, *(len(ticks) + 1 for ticks in re.findall("`+", report))])
    return f"## Scene changes\n\n{fence}text\n{report.rstrip()}\n{fence}\n"


def call(method, url, data=None):
    request = urllib.request.Request(url, method=method, data=json.dumps(data).encode() if data is not None else None,
                                     headers={"Authorization": f"Bearer {os.environ['TOKEN']}", "Accept": "application/vnd.github+json", "Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=60) as answer:
        return json.loads(answer.read() or b"null")


def comment(report):
    ended = json.loads(pathlib.Path(os.environ["GITHUB_EVENT_PATH"]).read_text(encoding="utf-8"))["workflow_run"]
    api = f"{os.environ['GITHUB_API_URL']}/repos/{os.environ['GITHUB_REPOSITORY']}"
    source = ended.get("head_repository") or {}
    branch = urllib.parse.quote(f"{(source.get('owner') or {}).get('login')}:{ended['head_branch']}", safe="")
    # a pull request that has moved on gets the report of its newer run
    numbers = [p["number"] for p in call("GET", f"{api}/pulls?state=open&head={branch}") if p["head"]["sha"] == ended["head_sha"]]
    if not numbers:
        print("no open pull request stands at this commit")
    for number in numbers:
        body = MARKER + "\n" + fenced(report)
        there = next((c for c in call("GET", f"{api}/issues/{number}/comments?per_page=100") if c["user"]["type"] == "Bot" and c["body"].startswith(MARKER)), None)
        if there:
            call("PATCH", f"{api}/issues/comments/{there['id']}", {"body": body})
        else:
            call("POST", f"{api}/issues/{number}/comments", {"body": body})
        print(f"pull request {number}: the comment is {'changed' if there else 'there'}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ways = parser.add_subparsers(dest="way", required=True)
    reporting = ways.add_parser("report")
    reporting.add_argument("--base", required=True, help="base commit of the pull request")
    reporting.add_argument("--head", required=True, help="head commit of the pull request, which is checked out")
    reporting.add_argument("--jage", default="jage")
    reporting.add_argument("--out", default="scene-diff.txt")
    ways.add_parser("comment").add_argument("report")
    args = parser.parse_args()
    if args.way == "comment":
        comment(pathlib.Path(args.report).read_text(encoding="utf-8", errors="replace"))
        return 0
    before = run("git", "merge-base", args.base, args.head).stdout.strip() or args.base
    text, failed = scene_report(args.jage, before, args.head)
    pathlib.Path(args.out).write_text(text, encoding="utf-8")
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as summary:
            summary.write(fenced(text))
    print(text)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
