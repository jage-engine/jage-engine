#!/usr/bin/env python3
"""Contract history gate (manual 02, "The tool contract"): an entry of cli/contract/v<major>/history.json that was pushed is never rewritten.

Usage: contract_history.py [<base commit>]. Each history.json of the merge base of the base commit (default origin/main; empty or all zeros:
HEAD~1, the first parent of a manual run) and HEAD must still exist, and its entries must stand first in the file of the checkout, unchanged
member for member and in their order; the merge base lets a branch cut before the base gained a minor pass until it rebases. cli.contract holds the rest (every minor a superset of the one before, the last entry equal to the shape files), so with this gate
a removed, renamed or retyped member can only go into a new folder v<major+1>. Exit 1 and one line per finding.
contract_history.py --self-test runs the comparison on texts of its own and the merge base in a repository it makes."""
import json
import pathlib
import subprocess
import sys

root = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(root / "tools" / "ci"))
from test_git import isolated_git  # noqa: E402
from test_temp import temp_dir  # noqa: E402


def compare(path, old_text, new_text):
    """Findings for one history file: old_text as the base has it, new_text as the checkout has it (None: the file is gone)."""
    if new_text is None:
        return [f"{path}: the base commit has it and the checkout does not: a pushed history is never removed"]
    try:
        old, new = json.loads(old_text)["minors"], json.loads(new_text)["minors"]
    except (ValueError, KeyError, TypeError) as e:
        return [f"{path}: not a history ({e})"]
    if not isinstance(old, list) or not isinstance(new, list):
        return [f"{path}: minors is no list"]
    findings = []
    if len(new) < len(old):
        findings.append(f"{path}: the base commit has {len(old)} entries, the checkout {len(new)}: a pushed entry is never removed")
    for i, entry in enumerate(old[:len(new)]):
        if json.dumps(entry) != json.dumps(new[i]):
            findings.append(f"{path}: entry {i} (minor {entry.get('minor')}) differs from the base commit's: a pushed entry is never rewritten, "
                            "a change that is no superset goes into a new folder v<major+1>")
    return findings


def git(repo, *args):
    return subprocess.run(["git", "-C", str(repo), *args], capture_output=True, text=True, encoding="utf-8", errors="replace")


def check(repo, base):
    """Findings and the number of histories compared: the checkout of `repo` against the merge base of `base` and HEAD."""
    if base.strip("0") == "":
        base = "HEAD~1"
    resolved = git(repo, "rev-parse", "--verify", "--quiet", base + "^{commit}")
    if resolved.returncode != 0:
        return [f"the base commit {base} is not in this checkout: fetch it (the push job checks out with fetch-depth 0)"], 0
    merge_base = git(repo, "merge-base", resolved.stdout.strip(), "HEAD")
    if merge_base.returncode != 0:
        return [f"the base commit {base} and HEAD have no merge base"], 0
    start = merge_base.stdout.strip()
    listed = git(repo, "ls-tree", "-r", "--name-only", start, "--", "cli/contract")
    paths = [p for p in listed.stdout.splitlines() if p.endswith("/history.json")]
    findings = []
    for path in paths:
        old = git(repo, "show", f"{start}:{path}").stdout
        current = pathlib.Path(repo) / path
        findings += compare(path, old, current.read_text(encoding="utf-8") if current.is_file() else None)
    return findings, len(paths)


def merge_base_case():
    """A branch cut before main gained a minor: compared with main's tip it would fail, with the merge base it passes."""
    with isolated_git(), temp_dir("contract-history") as work:
        repo = pathlib.Path(work)
        history = repo / "cli" / "contract" / "v1" / "history.json"
        history.parent.mkdir(parents=True)
        entry = lambda n: {"minor": n, "features": {"contract": {"contract": "object"}, **({f"f{n}": {}} if n else {})}}
        run = lambda *args: git(repo, "-c", "user.name=gate", "-c", "user.email=gate@invalid", "-c", "commit.gpgsign=false", *args)
        commit = lambda *entries: (history.write_text(json.dumps({"minors": list(entries)}, indent=2), encoding="utf-8"),
                                   run("add", "-A"), run("commit", "-q", "-m", "history"))
        if run("init", "-q", "-b", "main").returncode != 0:
            return ["git init fails in the self test's folder"]
        commit(entry(0))
        run("branch", "topic")
        commit(entry(0), entry(1))
        run("checkout", "-q", "topic")
        commit(entry(0), entry(1))
        passed, checked = check(repo, "main")
        run("checkout", "-q", "main")
        run("checkout", "-q", "-b", "behind", "main~1")
        behind, _ = check(repo, "main")
        stale = compare("history.json", run("show", "main:cli/contract/v1/history.json").stdout, history.read_text(encoding="utf-8"))
        out = []
        if passed or checked != 1:
            out.append(f"a branch that appends the same minor as main: {passed}, {checked} histories")
        if behind or not stale:
            out.append(f"a branch behind main by a minor: with the merge base {behind}, with main's tip {stale} (that one must fail)")
        return out


def self_test():
    a = {"minor": 0, "features": {"contract": {"contract": "object", "contract.major": "integer"}}}
    b = {"minor": 1, "features": {"contract": {"contract": "object", "contract.major": "integer"}, "new": {"name": "string"}}}
    text = lambda *entries: json.dumps({"minors": list(entries)}, indent=2)
    retyped = {"minor": 0, "features": {"contract": {"contract": "object", "contract.major": "string"}}}
    reordered = {"features": a["features"], "minor": 0}
    cases = [
        ("unchanged", text(a), text(a), 0),
        ("an entry appended", text(a), text(a, b), 0),
        ("written in another layout", text(a), json.dumps({"minors": [a, b]}), 0),
        ("an entry rewritten", text(a, b), text(retyped, b), 1),
        ("an entry removed", text(a, b), text(a), 1),
        ("the members reordered", text(a), text(reordered), 1),
        ("the file removed", text(a), None, 1),
        ("no history", text(a), "{}", 1),
    ]
    cases.append(("minors no list", text(a), json.dumps({"minors": 3}), 1))
    failed = [name for name, old, new, want in cases if len(compare("history.json", old, new)) != want]
    for name in failed:
        print(f"contract_history self-test: the case '{name}' gives {compare('history.json', *[c for c in cases if c[0] == name][0][1:3])}")
    merged = merge_base_case()
    for f in merged:
        print(f"contract_history self-test: the merge base case: {f}")
    print(f"contract_history self-test: {len(cases) - len(failed)} of {len(cases)} cases and the merge base case {'hold' if not merged else 'fail'}")
    return 1 if failed or merged else 0


def main(argv):
    if argv[1:] == ["--self-test"]:
        return self_test()
    base = argv[1] if len(argv) > 1 else "origin/main"
    findings, checked = check(root, base)
    for f in findings:
        print(f"contract_history: {f}")
    print(f"contract_history: {checked} histories of the merge base of {base} and HEAD checked, {len(findings)} findings")
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
