"""cli.templates' two players of coop: a host and a joiner of one project over the local-network mode, by address and join code with no key about (manual 01, "cli.templates").

The joiner starts once the host's log says it listens; the players run unpaced, so the joiner dumps its UI every 120 frames into one file,
and the run ends as soon as that file names both players; a material either player binds on a frame of play fails it."""
from __future__ import annotations

import os
import pathlib
import re
import secrets
import shutil
import socket
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools" / "ci"))
from project_copy import copy_project  # noqa: E402

UNSET = ("JAGE_TOKEN_KEY", "JAGE_TOKEN_KEY_ID", "JAGE_DOTNET_ROOT", "DOTNET_ROOT", "JAGE_SHADER_LIBRARY", "JAGE_FONT_LIBRARY", "JAGE_RUNTIME_ASSEMBLY",
         "JAGE_TESTING_ASSEMBLY", "JAGE_WATER_DATA", "JAGE_USER_DATA_DIR", "JAGE_ROOT")
DEADLINE_S = 240.0
FRAMES = 200000


def environment(work: pathlib.Path, home: str) -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if k not in UNSET}
    # the player log, which says when the host listens, lies below JAGE_USER_DATA_DIR, which wins over HOME, XDG_DATA_HOME and APPDATA (manual 26, "The player log")
    env.update(JAGE_BATCH="1", HOME=str(work / home), APPDATA=str(work / home / "roaming"),
               XDG_DATA_HOME=str(work / home / ".local" / "share"), JAGE_USER_CACHE_DIR=str(work / home / "cache"),
               JAGE_USER_DATA_DIR=str(work / home / "data"),
               JAGE_SHADER_CACHE=str(work / "shader-cache"),
               JAGE_NATIVE_CACHE=str(work / "native-cache"))
    return env


def unused_port() -> str:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("0.0.0.0", 0))
        return str(s.getsockname()[1])


def log_text(home: pathlib.Path) -> str:
    return "".join(log.read_text(encoding="utf-8", errors="replace") for log in home.rglob("player.log"))


def hosting(home: pathlib.Path) -> str:
    """The port the host's log says it hosts on (another one when 47853 is taken), empty before."""
    found = re.search(r"hosting on UDP port (\d+)", log_text(home))
    return found.group(1) if found else ""


def stop(process: subprocess.Popen[bytes]) -> None:
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=30)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def failure_log(output: str, player: str) -> str:
    lines = player.splitlines()
    startup = [line for line in lines if line.startswith("[info] startup")]
    tail = [line for line in lines if not line.startswith("[info] startup") and "built in play" not in line]
    return output[-2000:] + "\nplayer.log:\n" + "\n".join(startup + tail[-40:])


def main() -> int:
    jage, project, work, mode = sys.argv[1], pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3]), sys.argv[4]
    join = project.with_name(project.name + "-join")
    if join.exists():
        shutil.rmtree(join)
    copy_project(project, join)
    for home in ("home-host", "home-join"):
        if (work / home).exists():
            shutil.rmtree(work / home)
        (work / home).mkdir(parents=True)
    dump = join / "cache" / "join.ui.txt"
    steps = ",\n".join('{"frame": %d, "ui": "%s"}' % (f, dump.as_posix()) for f in range(120, FRAMES, 120))
    script = join / "tests" / "join.input.json"
    script.write_text("[" + steps + "]\n", encoding="utf-8")
    # the joiner types what the host's lobby shows; a port of its own keeps two runs of one machine apart
    code, search = str(secrets.randbelow(900000) + 100000), unused_port()
    built = subprocess.run([jage, "script", "build", str(join)], env=environment(work, "home-join"), cwd=work,
                           capture_output=True, text=True)
    if built.returncode != 0:
        print("the joining copy did not compile (%d):\n%s%s" % (built.returncode, built.stdout, built.stderr))
        return 1
    logs = {name: open(work / (name + ".log"), "wb") for name in ("host", "join")}
    host = subprocess.Popen([jage, "play", str(project), mode, "--frames", str(FRAMES), "--", "--host", "--port", "47853", "--discovery-port", search, "--join-code", code, "--name", "Ada"],
                            env=environment(work, "home-host"), cwd=work, stdout=logs["host"], stderr=subprocess.STDOUT)
    start = time.monotonic()
    joiner: subprocess.Popen[bytes] | None = None
    seen = ""
    named = False
    try:
        # the joiner starts once the host listens: a join that waits 15 s for an answer gives up, as a player's would
        while time.monotonic() - start < DEADLINE_S and host.poll() is None and not hosting(work / "home-host"):
            time.sleep(0.5)
        port = hosting(work / "home-host")
        if host.poll() is None and port:
            print("two players: the host listens on UDP port %s after %.1f s" % (port, time.monotonic() - start))
            joiner = subprocess.Popen([jage, "play", str(join), mode, "--frames", str(FRAMES), "--input", str(script), "--",
                                       "--join", "127.0.0.1", "--discovery-port", search, "--join-code", code, "--name", "Bea"],
                                      env=environment(work, "home-join"), cwd=work, stdout=logs["join"], stderr=subprocess.STDOUT)
        while joiner is not None and time.monotonic() - start < DEADLINE_S and host.poll() is None and joiner.poll() is None:
            if dump.is_file():
                seen = dump.read_text(encoding="utf-8", errors="replace")
                if "Ada" in seen and "Bea" in seen:
                    print("two players: the joiner's room names Ada and Bea after %.1f s" % (time.monotonic() - start))
                    named = True
                    break
            time.sleep(0.5)
    finally:
        if joiner is not None:
            stop(joiner)
        stop(host)
        for log in logs.values():
            log.close()
    said = {name: (work / (name + ".log")).read_text(encoding="utf-8", errors="replace") for name in logs}
    # a stopped player prints its issues: a material a joiner's first snapshot draws before anything bound it is one
    issues = [name + ": " + line.strip() for name in logs for line in said[name].splitlines() if line.strip().startswith("issue:") and "bound on a frame of play" in line]
    for name in logs:
        if re.search(r"(?<!\d)%s(?!\d)" % code, said[name] + log_text(work / ("home-" + name))):
            print("two players: the %s's log holds the join code" % name)
            return 1
    if named and not issues:
        return 0
    if named:
        print("two players: the run left issues:\n" + "\n".join(issues))
    else:
        print("the joiner's room never named both players within %.0f s (host %s, joiner %s):\n%s"
              % (DEADLINE_S, host.returncode, "not started" if joiner is None else joiner.returncode, seen[-3000:]))
    for name in logs:
        print("%s:\n%s" % (name, failure_log(said[name], log_text(work / ("home-" + name)))))
    return 1


if __name__ == "__main__":
    sys.exit(main())
