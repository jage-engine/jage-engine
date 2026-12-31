#!/usr/bin/env python3
"""Semantic diff gate of a JAGE project repository: for every scene or prefab a pull request changes,
runs `jage scene diff --git` between the merge base and the head and `jage scene validate` on the head,
writes the report as Markdown and, with --post, puts it on the pull request. Exit 1 when a changed
scene does not open cleanly. Standard library only."""
import argparse, json, os, pathlib, subprocess, sys, urllib.request

MARKER = "<!-- jage-scene-diff -->"

def run(*args):
    return subprocess.run(args, capture_output=True, text=True)

def has_scene(ref, path):
    return run("git", "cat-file", "-e", f"{ref}:{path}/scene.json").returncode == 0

def changed_scenes(before, head):
    out = run("git", "diff", "--name-only", "--no-renames", before, head, "--", "scenes", "prefabs").stdout.split()
    return sorted({"/".join(p.split("/")[:2]) for p in out if p.count("/") >= 2})

def report(jage, before, head):
    lines, failed = [MARKER, "## Scene changes", ""], False
    scenes = changed_scenes(before, head)
    if not scenes:
        return "\n".join(lines + ["No scene or prefab changed."]) + "\n", False
    for path in scenes:
        name = pathlib.PurePosixPath(path).name
        lines += [f"### {path}", ""]
        in_before, in_head = has_scene(before, path), has_scene(head, path)
        if not in_head:
            lines += ["Removed.", ""]
            continue
        if not in_before:
            lines += ["Added.", ""]
        else:
            diff = run(jage, "scene", "diff", "--git", ".", before, head, path)
            failed |= diff.returncode != 0
            lines += ["```text", (diff.stdout + diff.stderr).rstrip(), "```", ""]
        check = run(jage, "scene", "validate", ".", name)
        if check.returncode != 0:
            failed = True
            lines += ["Validation failed:", "", "```text", (check.stdout + check.stderr).rstrip(), "```", ""]
    return "\n".join(lines) + "\n", failed

def post(body, api, token, number):
    def call(method, url, data=None):
        req = urllib.request.Request(url, method=method, data=json.dumps(data).encode() if data is not None else None,
                                     headers={"Authorization": f"token {token}", "Content-Type": "application/json"})
        with urllib.request.urlopen(req) as r:
            return json.loads(r.read() or b"null")
    existing = next((c for c in call("GET", f"{api}/issues/{number}/comments") or [] if MARKER in c.get("body", "")), None)
    if existing:
        call("PATCH", f"{api}/issues/comments/{existing['id']}", {"body": body})
    else:
        call("POST", f"{api}/issues/{number}/comments", {"body": body})

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--base", required=True, help="base commit of the pull request")
    ap.add_argument("--head", required=True, help="head commit of the pull request")
    ap.add_argument("--jage", default=os.environ.get("JAGE_BIN", "jage"))
    ap.add_argument("--out", default="scene-diff.md")
    ap.add_argument("--post", action="store_true", help="comment on the pull request (API, TOKEN and PR in the environment)")
    args = ap.parse_args()
    before = run("git", "merge-base", args.base, args.head).stdout.strip() or args.base
    text, failed = report(args.jage, before, args.head)
    pathlib.Path(args.out).write_text(text, encoding="utf-8")
    print(text)
    if args.post:
        try:
            post(text, os.environ["API"], os.environ["TOKEN"], os.environ["PR"])
        except (KeyError, OSError, ValueError) as e:
            print(f"the comment could not be posted: {e!r}", file=sys.stderr)
    return 1 if failed else 0

if __name__ == "__main__":
    sys.exit(main())
