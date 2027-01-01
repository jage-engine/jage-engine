#!/usr/bin/env python3
"""The Mac application's start program opens the editor for a person and hands a command line on to jage (manual 01, "The engine as one zip").

Usage: app_launcher.py <jage-app> <jage>. A script stands for the engine's program: it runs the real jage for `version` and prints what it was given for
everything else, so no editor opens."""
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile

ENDS_WITH = 7


def main():
    starter, jage = sys.argv[1:3]
    problems = []
    with tempfile.TemporaryDirectory() as made:
        work = Path(made).resolve()
        contents = work / "JAGE.app/Contents"
        program = contents / "Resources/engine/bin/jage"
        for folder in (contents / "MacOS", program.parent, work / "My Game", work / "build"):
            folder.mkdir(parents=True)
        (work / "My Game/project.json").write_text("{}\n")
        (work / "notes.txt").write_text("a file to open\n")
        start = contents / "MacOS/JAGE"
        shutil.copy2(starter, start)
        program.write_text(f"""#!/bin/sh
if [ "$1" = version ]; then exec {shlex.quote(jage)} "$@"; fi
pwd -P
for given in "$@"; do printf '%s\\n' "$given"; done
exit {ENDS_WITH}
""")
        program.chmod(0o755)

        def run(*given):
            return subprocess.run([start, *given], cwd=work, capture_output=True, text=True, timeout=60)

        opens = str(work / "My Game")
        for given, wanted in (((), ["editor"]), (("-psn_0_12345",), ["editor", "-psn_0_12345"]), ((opens,), ["editor", opens]), (("My Game",), ["editor", "My Game"]),
                              ((".",), ["editor", "."]), (("notes.txt",), ["editor", "notes.txt"]), (("--help",), None), (("no-such-command", "--json"), None),
                              (("build", "My Game", "--platform", "macos"), None), (("editor", "My Game"), None)):
            wanted = list(given) if wanted is None else wanted
            done = run(*given)
            if done.returncode != ENDS_WITH or done.stdout.splitlines() != [str(work), *wanted]:
                problems.append(f"{list(given)}: exit {done.returncode}, {done.stdout.splitlines()}, wanted {wanted} in {work} {done.stderr}")
        told, asked = subprocess.run([jage, "version"], capture_output=True, text=True, timeout=60), run("version")
        if asked.returncode != 0 or asked.stdout != told.stdout or not asked.stdout.startswith("JAGE Engine "):
            problems.append(f"version: exit {asked.returncode}, {asked.stdout!r}, wanted {told.stdout!r} {asked.stderr}")
    print("\n".join(problems) or "app launcher: ok")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
