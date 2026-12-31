#!/usr/bin/env python3
"""Self-tests that make their own git repositories run as git runs a command of rebase --exec (manual 01, "Git in tests"):
GIT_DIR, GIT_WORK_TREE and GIT_INDEX_FILE name a scratch repository this check makes, and
contract_history.py --self-test, provenance.py --self-test (test_git.isolated_git) and tools.version's script (jage_test_isolate_git) still
pass and leave that repository byte for byte as it was: refs, config, HEAD, index and objects. The scratch repository lies in a temp folder; no variable
ever names this checkout's repository. Usage: check_git_isolation.py <engine root> <cmake>. Exit 1 and one line per finding."""
import hashlib
import os
import pathlib
import subprocess
import sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_git import environment  # noqa: E402
from test_temp import temp_dir  # noqa: E402

engine = pathlib.Path(sys.argv[1]).resolve()
cmake = sys.argv[2] if len(sys.argv) > 2 else "cmake"
findings = []


def snapshot(folder):
    """{relative path: sha256} of every file below `folder`."""
    return {p.relative_to(folder).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(folder.rglob("*")) if p.is_file()}


with temp_dir("git-isolation") as tmp:
    base = pathlib.Path(tmp)
    clean = environment(base / "home")
    caller = base / "caller"
    caller.mkdir()
    for args in (["init", "-q"], ["-c", "user.name=caller", "-c", "user.email=caller@invalid", "-c", "commit.gpgsign=false", "commit", "-q", "--allow-empty", "-m", "caller"],
                 ["tag", "caller-tag"]):
        subprocess.run(["git", "-C", str(caller), *args], env=clean, check=True, capture_output=True)
    git_dir = caller / ".git"
    before = snapshot(git_dir)
    if "HEAD" not in before or "config" not in before:
        findings.append(f"the scratch repository has no HEAD or config: {sorted(before)}")
    inherited = dict(clean, GIT_DIR=str(git_dir), GIT_WORK_TREE=str(caller), GIT_INDEX_FILE=str(git_dir / "index"))
    runs = [
        ("contract_history.py --self-test", [sys.executable, "-X", "utf8", "-I", str(engine / "tools" / "gates" / "contract_history.py"), "--self-test"]),
        ("provenance.py --self-test", [sys.executable, "-X", "utf8", "-I", str(engine / "tools" / "gates" / "provenance.py"), "--self-test"]),
        ("version_test.cmake", [cmake, f"-DJAGE_ROOT={engine}", f"-DWORK={base / 'version'}", "-P", str(engine / "tools" / "ci" / "version_test.cmake")]),
    ]
    for name, command in runs:
        done = subprocess.run(command, env=inherited, cwd=str(caller), capture_output=True, text=True)
        if done.returncode != 0:
            findings.append(f"{name} fails with the caller's GIT_ variables set (exit {done.returncode}): {(done.stdout + done.stderr).strip()[-600:]}")
        after = snapshot(git_dir)
        changed = sorted(k for k in before.keys() | after.keys() if before.get(k) != after.get(k))
        if changed:
            findings.append(f"{name} changed the repository GIT_DIR names: {', '.join(changed[:12])}{' ...' if len(changed) > 12 else ''}")
            before = after

for f in findings:
    print(f"git_isolation: {f}")
if not findings:
    print("git_isolation: contract_history, provenance and the version script leave the repository of the caller's GIT_DIR untouched")
sys.exit(1 if findings else 0)
