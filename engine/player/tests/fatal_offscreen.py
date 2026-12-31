"""player.fatal_offscreen: a built player given an unknown option or missing player.json
offscreen, headless or as a server prints to stderr and exits with code 2, never opening a modal box (even with CI and
JAGE_BATCH unset): a box waits for a click forever, so a run that has not ended after HANG_S is one (a hang guard, not a measure:
a case takes under 1 s on a calm Mac and up to 5 s under the thread sanitizer)."""

import os
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402

HANG_S = 120


def run_case(exe: str, args: list[str], expect_text: str, env: dict[str, str]) -> None:
    try:
        proc = subprocess.run(
            [exe, *args],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=HANG_S,
            env=env,
        )
    except subprocess.TimeoutExpired as exc:
        raise AssertionError(
            f"{args}: did not end within {HANG_S} s (blocked on a modal box)\n"
            f"stdout={exc.stdout!r}\nstderr={exc.stderr!r}"
        ) from exc
    if "--json" in args and proc.stdout:
        raise AssertionError(f"{args}: unexpected stdout on option error: {proc.stdout!r}")
    if proc.returncode != 2:
        raise AssertionError(
            f"{args}: expected exit code 2, got {proc.returncode}\n"
            f"stdout={proc.stdout}\nstderr={proc.stderr}"
        )
    if expect_text not in proc.stderr or "Error code 2" not in proc.stderr:
        raise AssertionError(
            f"{args}: stderr missing {expect_text!r} or 'Error code 2'\n"
            f"stdout={proc.stdout}\nstderr={proc.stderr}"
        )


def main() -> int:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <layout_dir> <exe_name>", file=sys.stderr)
        return 2
    layout, exe_name = sys.argv[1], sys.argv[2]
    env = {k: v for k, v in os.environ.items() if k not in ("CI", "JAGE_BATCH")}
    with temp_dir("player-fatal") as tmp:
        copy = os.path.join(tmp, "built")
        copy_project(layout, copy, layout=True)
        exe = os.path.join(copy, exe_name)
        run_case(exe, ["--offscreen", "--not-an-option"], "unknown option --not-an-option", env)
        run_case(exe, ["--not-an-option", "--offscreen"], "unknown option --not-an-option", env)
        run_case(exe, ["--headless", "--not-an-option"], "unknown option --not-an-option", env)
        run_case(exe, ["--server", "--not-an-option"], "unknown option --not-an-option", env)
        for flags in (["--json", "--not-an-option"], ["--not-an-option", "--json"]):
            run_case(exe, ["--headless", *flags], "unknown option --not-an-option", env)
        # early exit before option parsing: player.json absent beside the executable
        os.remove(os.path.join(copy, "player.json"))
        run_case(exe, ["--offscreen"], "no player.json", env)
        run_case(exe, ["--headless"], "no player.json", env)
        run_case(exe, ["--server"], "no player.json", env)
    return 0


if __name__ == "__main__":
    sys.exit(main())
