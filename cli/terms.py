#!/usr/bin/env python3
"""The terms of Microsoft's files on the command line (manual 28, "Files by Microsoft"), on every system: JAGE_TEST_TERMS names a folder of texts for which a
test build asks as a Windows engine asks for its own. The first command prints them once on stderr and its stdout stays byte for byte, --json included; another
hash prints them again; a person's folder that takes no file prints them each time and refuses nothing; `jage licences` lists the texts and the answer; an editor
under JAGE_BATCH=1 opens no window and prints them as well; without the folder nothing is said. Usage: terms.py <jage>"""
import json
import os
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools" / "ci"))
from test_temp import temp_dir  # noqa: E402

jage = os.path.abspath(sys.argv[1])
FIRST = "The Windows version of JAGE contains files by Microsoft."
failures = []


def check(ok, what):
    if not ok:
        failures.append(what)


with temp_dir("terms") as made:
    work = pathlib.Path(made)
    texts = work / "licences"
    texts.mkdir()

    def index(digest):
        (texts / "terms.json").write_text(json.dumps({"format": "jage-terms", "hash": digest, "texts": [{"title": "DirectX 12", "file": "directx-12.txt", "covers": ["D3D12Core.dll"]}]}), encoding="utf-8")

    def run(*args, person="person", asks=True):
        env = dict(os.environ, JAGE_BATCH="1", JAGE_USER_DATA_DIR=str(work / person))
        env.pop("JAGE_TEST_TERMS", None)
        if asks:
            env["JAGE_TEST_TERMS"] = str(texts)
        return subprocess.run([jage, *args], capture_output=True, encoding="utf-8", errors="replace", env=env, cwd=work, timeout=240)

    index("one")
    silent = run("licences", asks=False)
    check(silent.returncode == 0 and "no licence text to agree to" in silent.stdout and silent.stderr == "", f"without the texts jage licences says {silent.stdout!r} {silent.stderr!r}")
    plain = run("help", asks=False)
    check(FIRST not in plain.stderr, "a system without files of Microsoft prints their terms")

    waiting = json.loads(run("licences", "--json").stdout)
    check(waiting["accepted"] is None and [t["title"] for t in waiting["texts"]] == ["DirectX 12"] and waiting["texts"][0]["path"].endswith("/licences/directx-12.txt"), f"before an answer jage licences --json says {waiting}")

    first, second = run("help"), run("help")
    check(first.stderr.count(FIRST) == 1 and "By going on you agree" in first.stderr and "/licences" in first.stderr, f"the first command does not print the terms once on stderr: {first.stderr!r}")
    check(first.returncode == 0 and first.stdout == plain.stdout == second.stdout, "the terms change the output of a command")
    check(FIRST not in second.stderr, "the second command prints the terms again")
    said = run("licences")
    check("accepted by going on in the command line on 2" in said.stdout and FIRST not in said.stderr, f"jage licences says {said.stdout!r}")
    check(json.loads(run("licences", "--json").stdout)["accepted"]["by"] == "command line", "jage licences --json does not name the command line's answer")

    # --json: the same bytes with the terms and without them
    as_json = [run("contract", "--json", person=f"json-{asks}", asks=asks) for asks in (True, False)]
    check(FIRST in as_json[0].stderr and as_json[0].returncode == as_json[1].returncode == 0 and as_json[0].stdout == as_json[1].stdout and json.loads(as_json[0].stdout), "the terms change the output of --json")

    index("two")
    check(FIRST in run("help").stderr and FIRST not in run("help").stderr, "other texts are not printed once")

    # a file where the person's folder would lie
    (work / "closed").write_text("a file", encoding="utf-8")
    for _ in range(2):
        closed = run("help", person="closed")
        check(closed.returncode == 0 and closed.stderr.count(FIRST) == 1 and closed.stdout == plain.stdout, f"a folder that takes no file: exit {closed.returncode}, {closed.stderr!r}")

    # no window under JAGE_BATCH=1: the editor prints the text and goes on
    if run("help", "editor").returncode == 0:  # a server's jage has none
        editor = run("editor", "--headless", "--frames", "1", person="editor")
        check(editor.returncode == 0 and editor.stderr.count(FIRST) == 1, f"a headless editor: exit {editor.returncode}, {editor.stderr[-600:]!r}")
        check(FIRST not in run("editor", "--headless", "--frames", "1", person="editor").stderr, "a second headless editor prints the terms again")

for f in failures:
    print(f"terms: {f}")
sys.exit(1 if failures else 0)
