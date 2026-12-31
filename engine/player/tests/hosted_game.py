#!/usr/bin/env python3
"""player.hosted_game: the hosted game of tests/hosted-game under jage serve, joined by two jage play clients (offscreen, headless without a
graphics device), a trade each and an end by a termination signal with exit 0; the first client's --frame-summary and --frame-times as a
joined client; the second client under --fixed-hz 60, whose network time follows the real clock since its server is another process: the
other captain's name never returns to empty, its interpolation tick never goes back (manual 29, "A hosted game project"). The three
processes share one user data root and write the role folders server, client and client-2 (manual 04, "Role folders"); every log is complete
and only its process's. An option no module of this engine reads and a value out of range each end the process with an error.
Two server processes use one save. The second moves the crate it found and commits again.
Usage: hosted_game.py <jage> <project> <out>. Every wait is bounded and waits for a log line or an exit, never for a fixed time."""
import atexit
import glob
import os
import re
import secrets
import shutil
import signal
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from child_stop import start_child, stop_children  # noqa: E402
from project_copy import copy_project  # noqa: E402

JAGE, PROJECT, OUT = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2]), os.path.abspath(sys.argv[3])
WAIT = 120  # seconds for one log line or one exit on a loaded shared runner
DEADLINE = time.monotonic() + 1000  # the whole run, below the ctest TIMEOUT of 1200 s, so this script ends and cleans up first
NAME = "HostedGame"
running = []


def left():
    return max(1.0, min(WAIT, DEADLINE - time.monotonic()))


def stop_all():
    stop_children(running)


def terminated(signum, frame):
    stop_all()
    sys.exit(128 + signum)


atexit.register(stop_all)
signal.signal(signal.SIGTERM, terminated)
if hasattr(signal, "SIGHUP"):
    signal.signal(signal.SIGHUP, terminated)


def fail(message):
    stop_all()
    print("player.hosted_game: " + message)
    for name in sorted(os.listdir(OUT)):
        if name.endswith((".log", ".out", ".err")):
            with open(os.path.join(OUT, name), encoding="utf-8", errors="replace") as f:
                print("--- " + name + "\n" + "".join(f.readlines()[-40:]))
    sys.exit(1)


def run(args, env, timeout, what):
    """A tracked child (its own process group or tree), so a kill on any exit reaches what it started."""
    p = start_child(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
    running.append(p)
    try:
        out, err = p.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        fail(what + " did not end within " + str(int(timeout)) + " s")
    return subprocess.CompletedProcess(args, p.returncode, out, err)


def build(project, *extra):
    r = run([JAGE, "script", "build", project, *extra], None, max(1.0, DEADLINE - time.monotonic()), "jage script build " + project)
    if r.returncode != 0:
        fail("jage script build " + project + " exits " + str(r.returncode) + ":\n" + r.stdout + r.stderr)


def root(name):
    return os.path.join(OUT, "root-" + name)


def environment(tag, data_root=None):
    # JAGE_USER_DATA_DIR names the process's user data root on every platform; HOME and the system's variables point below OUT as well
    h = os.path.join(OUT, "home")
    os.makedirs(h, exist_ok=True)
    env = dict(os.environ, JAGE_TOKEN_KEY=KEY, JAGE_TOKEN_KEY_ID="1", CI="1", JAGE_USER_DATA_DIR=root(data_root or tag))
    # one user cache below OUT for every process: the shaders a cold start compiles are compiled once
    env["JAGE_USER_CACHE_DIR"] = os.path.join(OUT, "cache")
    env.update(HOME=h, XDG_DATA_HOME=os.path.join(h, "data"), XDG_CACHE_HOME=os.path.join(h, "cache"), APPDATA=os.path.join(h, "roaming"), LOCALAPPDATA=os.path.join(h, "local"))
    return env


def log_path(data_root, folder):
    return os.path.join(root(data_root), NAME, folder, "player.log")


def start(tag, args, data_root, folder):
    log = log_path(data_root, folder)
    if os.path.exists(log):
        os.remove(log)
    with open(os.path.join(OUT, tag + ".out"), "w") as out, open(os.path.join(OUT, tag + ".err"), "w") as err:
        p = start_child([JAGE, *args], stdout=out, stderr=err, env=environment(tag, data_root))
    running.append(p)
    return p, log


def read(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def wait_for(process, log, pattern, what):
    deadline = time.monotonic() + left()
    while time.monotonic() < deadline:
        m = re.search(pattern, read(log))
        if m:
            return m
        if process.poll() is not None:
            fail(what + ": the process ended with " + str(process.returncode) + " before its log said so")
        time.sleep(0.05)
    fail(what + ": not in the log within " + str(WAIT) + " s")


def finish(process, tag, log):
    try:
        rc = process.wait(timeout=left())
    except subprocess.TimeoutExpired:
        fail(tag + " did not end within " + str(WAIT) + " s")
    if os.path.exists(log):
        shutil.copyfile(log, os.path.join(OUT, tag + ".log"))
    if rc != 0:
        fail(tag + " exits " + str(rc))
    return read(os.path.join(OUT, tag + ".log"))


def end(process):
    """The termination a service manager sends: the server says so and ends by itself."""
    if sys.platform == "win32":
        process.send_signal(signal.CTRL_BREAK_EVENT)
    else:
        os.killpg(process.pid, signal.SIGTERM)


def play():
    server, slog = start("server", ["serve", GAME, "--", "--server", "harbour", "--port", "0"], "shared", "server")
    port = wait_for(server, slog, r"server: listening on UDP port (\d+)", "the server listening").group(1)
    clients = []
    for name, account, character, folder in (("Anne", "1", "11", "client"), ("Bart", "2", "12", "client-2")):
        tag = name.lower()
        extra = ["--frame-summary", "--frame-times", os.path.join(OUT, "anne-frames.csv")] if tag == "anne" else ["--fixed-hz", "60"]
        p, clog = start(tag, ["play", GAME, CLIENT_MODE, *extra, "--", "--connect", "udp://127.0.0.1:" + port, "--name", name,
                              "--account-id", account, "--character-id", character, "--expect", "Anne,Bart", "--seconds", str(WAIT)], "shared", folder)
        wait_for(p, clog, "client " + name + ": in game", name + " in game")
        clients.append((p, tag, clog))
    logs = {tag: finish(p, tag, clog) for p, tag, clog in clients}
    end(server)
    logs["server"] = finish(server, "server", slog)
    if "server harbour: terminated" not in logs["server"]:
        fail("the server did not end by the termination signal")
    rotated = glob.glob(os.path.join(root("shared"), NAME, "*", "player-prev.log"))
    if rotated:
        fail("a start rotated a log of another process away: " + ", ".join(rotated))
    for tag, own, other in (("anne", "client Anne: in game", "client Bart"), ("bart", "client Bart: in game", "client Anne")):
        if own not in logs[tag] or other in logs[tag]:
            fail("the log of " + tag + " is not its own whole run")
    if "client Anne" in logs["server"] or "client Bart" in logs["server"]:
        fail("the server's log is not its own whole run")
    return logs


def saved_world():
    project = os.path.join(OUT, "streamed")
    generated = run([JAGE, "scene", "generate", project, "--world", "12x1", "--cell", "64", "--distribution", "4,4,4,4",
                     "--entities", "45", "--colliders", "2,2,2,2", "--collider-total", "23", "--terrain", "17"],
                    environment("generate"), left(), "jage scene generate")
    if generated.returncode:
        fail("could not generate the streamed world: " + generated.stdout + generated.stderr)
    args = ["serve", GAME, "--", "--server", "coop", "--port", "0", "--project", project, "--world", "world",
            "--spawn", "96,75,32", "--save-world", os.path.join(OUT, "save")]
    for tag, expected in (("save", "saved gold 990 and a crate at 96"), ("resume", "restored gold 990 and moved the saved crate to 100")):
        process, log = start(tag, args, tag, "server")
        if expected not in finish(process, tag, log):
            fail("missing " + expected)
        print("player.hosted_game: " + expected)


if os.path.isdir(OUT):
    shutil.rmtree(OUT)
os.makedirs(OUT)
KEY = secrets.token_hex(32)
GAME = os.path.join(OUT, "game")
copy_project(PROJECT, GAME)
build(GAME, "--server")
build(GAME)
# the clients draw offscreen as a player does; a machine without a graphics device runs them headless and says so
# the probe's start compiles the shaders into the shared cache, bounded by the run's deadline as a build is
probe = run([JAGE, "play", GAME, "--offscreen", "--frames", "1"], environment("probe"), max(1.0, DEADLINE - time.monotonic()), "the device probe")
CLIENT_MODE = "--headless" if "no native graphics device" in probe.stdout + probe.stderr else "--offscreen"
if CLIENT_MODE == "--headless" and (sys.platform in ("darwin", "win32") or os.environ.get("JAGE_REQUIRE_VULKAN", "") not in ("", "0")) and os.environ.get("JAGE_RHI_NO_NATIVE_DEVICE") != "1":
    fail("a graphics device is declared on this machine (manual 01) and none was made: " + probe.stdout + probe.stderr)
if CLIENT_MODE == "--headless":
    print("no graphics device: the clients run headless, their drawing is not checked")
saved_world()
logs = play()
for c in ("11", "12"):
    if "body player-" + c + " traded" not in logs["server"]:
        fail("the body of character " + c + " did not trade")
for tag, other in (("anne", "12"), ("bart", "11")):
    if "sees ship player-" + other + ":" not in logs[tag]:
        fail(tag + " did not read the other player's NetActor id player-" + other)
    names = re.findall(r"sees ship player-" + other + r": '([^']*)'", logs[tag])
    flips = sum(1 for i in range(1, len(names)) if names[i] == "" and any(names[:i]))
    if flips != 0:
        fail(tag + " saw the name of player-" + other + " return to empty " + str(flips) + " times after it was seen")
    if "the interpolation tick went back 0 times" not in logs[tag]:
        fail("the interpolation tick of " + tag + " went back: " + "; ".join(re.findall(r"interpolation tick went back[^\n]*", logs[tag])))
played = read(os.path.join(OUT, "anne.out"))
timed = re.search(r"^frame times: (\d+) frames", played, re.M)
if not timed or int(timed.group(1)) == 0 or not re.search(r"^steps per frame: 0: \d+, 1: \d+, 2: \d+, 3 or more: \d+$", played, re.M):
    fail("the joined client's --frame-summary printed no frame times or no steps per frame:\n" + played)
if not re.search(r"^clock of [^:\n]+: \d+ frames after its first 60 synchronised ones: step pairs \d+ \(\d+ in all\), not locked \d+, placements \d+ \(\d+ in all\), least margin [0-9.]+ ticks; (no command|first command in synchronised frame \d+), (never locked|first lock in synchronised frame \d+, not locked after it \d+);", played, re.M):
    fail("the joined client's --frame-summary printed no line of its client clock:\n" + played)
rows = read(os.path.join(OUT, "anne-frames.csv")).splitlines()
if len(rows) < 2 or not rows[0].startswith("frame,ms,"):
    fail("the joined client's --frame-times file holds no frames: " + str(len(rows)) + " lines")
# what this server does not know or refuses ends the process with an error code, never a server process without its server
for extra, message in ((["--tide", "3"], "nobody knows --tide"), (["--release-wait", "9999"], "release_wait_seconds takes a number from 1 to 3600")):
    r = run([JAGE, "serve", GAME, "--", "--server", "harbour", "--port", "0", *extra], environment("refused"), left(), "jage serve with " + " ".join(extra))
    if r.returncode == 0 or message not in r.stdout + r.stderr:
        fail("jage serve with " + " ".join(extra) + " exited " + str(r.returncode) + ":\n" + r.stdout + r.stderr)
print("player.hosted_game: two clients traded and left, the server ended with its termination, the joined client timed " + timed.group(1) + " frames, an unknown option and a refused value end with an error")
