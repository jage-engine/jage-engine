#!/usr/bin/env python3
"""player.built_version, a_built_il_server_admits_a_client_run_from_sources: the hosted game of tests/hosted-game built as an IL server
(jage build --server) carries player.code equal to jage script build's sources hash, and so does its NativeAOT client build; the built
server sends that code (the manifest sets it before the game's assembly loads); the NativeAOT client of the tree and a jage play client of
it join; after one comment line in the game's code a NativeAOT client and a jage play client of the edited tree are refused with
VersionMismatch and both codes in their lines and the server's; the server started again with --accept-code <the edited code> and
--accept-build says so for each and admits the edited client, through the built server's own options; a built client refuses both
options (manual 27, "Protocol version"). The phase "server" (the only one where the desktop has no built client: Linux) builds and runs
the IL server only, with jage play clients run headless, which need no renderer: the same tree joins, one comment line later it is
refused with both codes, --accept-code and --accept-build reach the built server and admit the edited client, and the server build's own
executable started without --server refuses --accept-code with exit 2. The phase "server-only project" adds a project the entry references
with JageRole="server": the NativeAOT client package holds no string of it, the client and the built server of the tree send one code and
join without --accept-code or a warning, a server-only change keeps that code and the old client joining, a shared change refuses it. Mode
"both" (macOS, Windows) also runs the mirror case, a client-only project excluded from the IL server and called by the NativeAOT client. Usage: built_version.py <jage> <project> <out> <platform> [both|server]. Every wait is bounded and waits
for a log line or an exit."""
import atexit
import hashlib
import json
import os
import re
import secrets
import shutil
import signal
import subprocess
import sys
import threading
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from child_stop import start_child, stop_children  # noqa: E402
from project_copy import copy_project  # noqa: E402
import shader_seed  # noqa: E402
from test_temp import process_alive  # noqa: E402

HOLD_SERVER = len(sys.argv) >= 5 and sys.argv[1] == "--hold-server"
JAGE = "" if HOLD_SERVER else os.path.abspath(sys.argv[1])
PROJECT = "" if HOLD_SERVER else os.path.abspath(sys.argv[2])
ROOT = os.path.abspath(sys.argv[3])
PLATFORM = "" if HOLD_SERVER else sys.argv[4]
MODE = "" if HOLD_SERVER else (sys.argv[5] if len(sys.argv) > 5 else "both")
OUT = ROOT
CLIENTS = True
WAIT = 120
DEADLINE = time.monotonic() + 1700
TAG = hashlib.sha1(ROOT.encode()).hexdigest()[:8]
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
    print("player.built_version: " + message)
    for name in sorted(os.listdir(OUT)):
        if name.endswith((".log", ".out", ".err")):
            with open(os.path.join(OUT, name), encoding="utf-8", errors="replace") as f:
                print("--- " + name + "\n" + "".join(f.readlines()[-40:]))
    sys.exit(1)


def run(args, env, what):
    p = start_child(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
    running.append(p)
    try:
        out, err = p.communicate(timeout=max(1.0, DEADLINE - time.monotonic()))
    except subprocess.TimeoutExpired:
        fail(what + " did not end in time")
    if p.returncode != 0:
        fail(what + " exits " + str(p.returncode) + ":\n" + out + err)
    return out + err


def home(tag):
    return os.path.join(OUT, "home-" + tag)


def environment(tag):
    # each process logs into a home of its own below OUT, on Windows through APPDATA
    h = home(tag)
    os.makedirs(h, exist_ok=True)
    env = dict(os.environ, JAGE_TOKEN_KEY=KEY, JAGE_TOKEN_KEY_ID="1", CI="1")
    env.pop("JAGE_USER_CACHE_DIR", None)
    env.pop("JAGE_USER_DATA_DIR", None)
    env.update(HOME=h, XDG_DATA_HOME=os.path.join(h, "data"), XDG_CACHE_HOME=os.path.join(h, "cache"), APPDATA=os.path.join(h, "roaming"), LOCALAPPDATA=os.path.join(h, "local"))
    return env


def log_path(tag):
    # a macOS application bundle (the client) logs under Library/Logs, a plain folder or jage play under Application Support; each below its role folder
    if os.name == "nt":
        bases = [os.path.join(home(tag), "roaming", NAME)]
    elif sys.platform == "darwin":
        bases = [os.path.join(home(tag), "Library", "Application Support", NAME), os.path.join(home(tag), "Library", "Logs", NAME)]
    else:
        bases = [os.path.join(home(tag), "data", NAME)]
    return [os.path.join(b, role, "player.log") for b in bases for role in ("server", "client")]


def read(paths):
    text = ""
    for path in paths if isinstance(paths, list) else [paths]:
        try:
            with open(path, encoding="utf-8", errors="replace") as f:
                text += f.read()
        except OSError:
            pass
    return text


def start(tag, args, pid_file=None):
    log = log_path(tag)
    for path in log:
        if os.path.exists(path):
            os.remove(path)
    with open(os.path.join(OUT, tag + ".out"), "w") as out, open(os.path.join(OUT, tag + ".err"), "w") as err:
        p = start_child(args, stdout=out, stderr=err, env=environment(tag), pid_file=pid_file)
    running.append(p)
    return p, log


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


def layout_of(out):
    apps = [n for n in os.listdir(out) if n.endswith(".app")]
    if apps:
        name = apps[0][:-4]
        return os.path.join(out, apps[0], "Contents", "Resources"), os.path.join(out, apps[0], "Contents", "MacOS", name)
    return out, os.path.join(out, "jage-player.exe" if os.name == "nt" else "jage-player")


def manifest_code(out):
    layout, _ = layout_of(out)
    with open(os.path.join(layout, "manifest.json"), encoding="utf-8") as f:
        return json.load(f)["player"].get("code", "")


def manifest_identity(out):
    """(build, content, code) of a build's manifest: what Application.BuildId, ContentId and CodeId must read there."""
    layout, _ = layout_of(out)
    with open(os.path.join(layout, "manifest.json"), encoding="utf-8") as f:
        m = json.load(f)
    return m["identity"]["build"], m["identity"]["content"], m["player"].get("code", "")


def identity(process, log, what):
    m = wait_for(process, log, r"hostedgame: identity: build ([0-9a-f]*), content ([0-9a-f]*), code ([0-9a-f]*)\n", what + " names its identity")
    return m.group(1), m.group(2), m.group(3)


def game_args(port):
    return ["--connect", "udp://127.0.0.1:" + port, "--name", "Anne", "--account-id", "1", "--character-id", "11", "--expect", "Anne", "--seconds", str(WAIT)]


def client(tag, port):
    return start(tag, [JAGE, "play", GAME, "--headless", "--"] + game_args(port))


def built_client(tag, out, port):
    # batch mode: the hosted game issues its own ticket from JAGE_TOKEN_KEY, which a shipped windowed client never holds
    _, client_exe = layout_of(out)
    return start(tag, [client_exe, "--offscreen", "--batch-mode", "--"] + game_args(port))


def joined(process, log, what):
    wait_for(process, log, "client Anne: in game", what)
    try:
        process.wait(timeout=left())
    except subprocess.TimeoutExpired:
        fail(what + ": did not end")


def refused(process, log, what):
    return wait_for(process, log, r"version-mismatch, it runs other game code \(this client's ([0-9a-f]{16}), the server's ([0-9a-f]{16})\)", what)


def built_server(tag, extra, folder="server", pid_file=None):
    _, server_exe = layout_of(os.path.join(OUT, folder))
    p, log = start(tag, [server_exe, "--server", "--batch-mode"] + extra + ["--", "--server", "harbour", "--port", "0"], pid_file=pid_file)
    return p, log, wait_for(p, log, r"server: listening on UDP port (\d+)", "the built server " + tag + " listening").group(1)


def hold_server_child(server_dir, out_dir, pid_file):
    global OUT, KEY, NAME
    OUT = os.path.abspath(out_dir)
    os.makedirs(OUT, exist_ok=True)
    KEY = os.environ["JAGE_TOKEN_KEY"]
    NAME = "HostedGameVersion"
    proc, _, port = built_server("server-death", [], folder=os.path.abspath(server_dir), pid_file=pid_file)
    with open(pid_file, encoding="utf-8") as f:
        server_pid = int(f.read().strip())
    print(f"ready {server_pid} {proc.pid} {port}", flush=True)
    time.sleep(600)


def check_parent_death(server_dir):
    death_dir = os.path.join(OUT, "parent-death")
    if os.path.isdir(death_dir):
        shutil.rmtree(death_dir)
    os.makedirs(death_dir)
    pid_file = os.path.join(death_dir, "server.pid")
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    holder = subprocess.Popen(
        [sys.executable, "-X", "utf8", "-I", os.path.abspath(__file__), "--hold-server", os.path.abspath(server_dir), death_dir, pid_file],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        env=dict(os.environ, JAGE_TOKEN_KEY=KEY),
        creationflags=flags,
        start_new_session=os.name != "nt",
    )
    running.append(holder)
    ready_box = [""]

    def _read_ready():
        if holder.stdout is not None:
            ready_box[0] = holder.stdout.readline().strip()

    reader = threading.Thread(target=_read_ready, daemon=True)
    reader.start()
    reader.join(timeout=left())
    ready_line = ready_box[0]
    if not ready_line.startswith("ready "):
        if holder.poll() is None:
            holder.kill()
            holder.wait(timeout=5)
        err = holder.stderr.read() if holder.stderr is not None else ""
        fail(f"parent-death holder did not start its server ({ready_line!r}): {err}")
    parts = ready_line.split()
    server_pid, guard_pid = int(parts[1]), int(parts[2])
    watch_pids = [server_pid] if guard_pid == server_pid else [server_pid, guard_pid]
    if not process_alive(server_pid):
        fail(f"built server (pid {server_pid}) was not alive before parent kill")
    killed_at = time.monotonic()
    if os.name == "nt":
        holder.kill()
    else:
        os.kill(holder.pid, signal.SIGKILL)
    holder.wait(timeout=10)
    if holder.stdout is not None:
        holder.stdout.close()
    if holder.stderr is not None:
        holder.stderr.close()
    deadline = time.monotonic() + 8.0
    while time.monotonic() < deadline and any(process_alive(pid) for pid in watch_pids):
        time.sleep(0.05)
    took = time.monotonic() - killed_at
    alive = [pid for pid in watch_pids if process_alive(pid)]
    if alive:
        for pid in alive:
            if os.name == "nt":
                subprocess.run(["taskkill", "/T", "/F", "/PID", str(pid)], capture_output=True, timeout=30)
            else:
                try:
                    os.kill(pid, signal.SIGTERM)
                    end_by = time.monotonic() + 3.0
                    while time.monotonic() < end_by and process_alive(pid):
                        time.sleep(0.05)
                    if process_alive(pid):
                        os.kill(pid, signal.SIGKILL)
                except OSError:
                    pass
        fail(f"built server processes {alive} were still running {took:.2f} s after parent {holder.pid} was killed")
    print(f"player.built_version: built server (pid {server_pid}) exited in {took:.2f} s after parent kill")


def phase(clients):
    """One phase in its own folder below the root: "clients" or "server"."""
    global OUT, CLIENTS, KEY, NAME, GAME
    CLIENTS = clients
    OUT = os.path.join(ROOT, "clients" if clients else "server-only")
    if os.path.isdir(OUT):
        shutil.rmtree(OUT)
    os.makedirs(OUT)
    KEY = secrets.token_hex(32)
    NAME = "HostedGameVersion"
    GAME = os.path.join(OUT, "game")
    copy_project(PROJECT, GAME)
    shader_seed.take(GAME, PLATFORM)
    with open(os.path.join(GAME, "project.json"), encoding="utf-8") as f:
        pj = json.load(f)
    pj["name"] = NAME
    pj.setdefault("settings", {}).setdefault("player", {})["bundle_identifier"] = "de.silentfuture.jage-test.hosted-game-version"
    with open(os.path.join(GAME, "project.json"), "w", encoding="utf-8") as f:
        json.dump(pj, f, indent=2)
        f.write("\n")

    built = run([JAGE, "script", "build", GAME], None, "jage script build")
    sources = re.search(r'"sources": "([0-9a-f]{64})"', built)
    if not sources:
        fail("jage script build named no sources hash:\n" + built)
    sources = sources.group(1)
    run([JAGE, "build", GAME, "--platform", PLATFORM, "--out", os.path.join(OUT, "server"), "--server", "--lock-wait", "600"], None, "jage build --server")
    if manifest_code(os.path.join(OUT, "server")) != sources:
        fail("player.code of the server " + manifest_code(os.path.join(OUT, "server")) + " is not the sources hash " + sources)
    if not clients:
        manifest = os.path.join(GAME, "project.json")
        with open(manifest, "rb") as f:
            original = f.read()
        assembly = json.loads(re.search(r'"assembly": ("(?:[^"\\]|\\.)*")', built).group(1))
        pj["settings"]["player"]["assemblies"] = [os.path.relpath(assembly, GAME).replace(os.sep, "/")]
        with open(manifest, "w", encoding="utf-8") as f:
            json.dump(pj, f)
        try:
            review = subprocess.run([JAGE, "build", GAME, "--platform", PLATFORM, "--server", "--out", os.path.join(OUT, "review"),
                                     "--lock-wait", "600"], capture_output=True, text=True, timeout=left())
            log = review.stdout + review.stderr
            if not review.returncode or os.path.basename(assembly) not in log or "--development" not in log:
                fail("a finished server must refuse a named development assembly:\n" + log)
        finally:
            with open(manifest, "wb") as f:
                f.write(original)
    if not CLIENTS:
        check_parent_death(os.path.join(OUT, "server"))
    if CLIENTS:
        run([JAGE, "build", GAME, "--platform", PLATFORM, "--out", os.path.join(OUT, "client"), "--lock-wait", "600"], None, "jage build (NativeAOT client)")
        shader_seed.keep(GAME, PLATFORM)
        if manifest_code(os.path.join(OUT, "client")) != sources:
            fail("player.code of the client " + manifest_code(os.path.join(OUT, "client")) + " is not the sources hash " + sources)

    server, slog, port = built_server("server", [])
    # each built side reads its own manifest's build and content ids; both read one code id
    server_id = identity(server, slog, "the built server")
    if server_id != manifest_identity(os.path.join(OUT, "server")):
        fail("the built server reads " + str(server_id) + ", its manifest names " + str(manifest_identity(os.path.join(OUT, "server"))))
    if CLIENTS:
        aot, aotlog = built_client("aot", os.path.join(OUT, "client"), port)
        aot_id = identity(aot, aotlog, "the NativeAOT client")
        if aot_id != manifest_identity(os.path.join(OUT, "client")) or aot_id[2] != server_id[2] or aot_id[0] == server_id[0]:
            fail("the client reads " + str(aot_id) + " and the server " + str(server_id) + ": one code id and two build ids expected")
        joined(aot, aotlog, "the NativeAOT client of the same tree in game")
    admitted, alog = client("admitted", port)
    if identity(admitted, alog, "the source-run client") != ("", "", ""):
        fail("an unbuilt jage play client names a game identity")
    joined(admitted, alog, "the source-run client of the same tree in game")

    with open(os.path.join(GAME, "source", "Game.cs"), "a", encoding="utf-8") as f:
        f.write("// one more line\n")
    edited = re.search(r'"sources": "([0-9a-f]{64})"', run([JAGE, "script", "build", GAME], None, "jage script build of the edited tree"))
    if not edited or edited.group(1) == sources:
        fail("the edited tree's sources hash did not move")
    edited = edited.group(1)[:16]
    edited_clients = [("refused", lambda: client("refused", port))]
    if CLIENTS:
        run([JAGE, "build", GAME, "--platform", PLATFORM, "--out", os.path.join(OUT, "client-edited"), "--lock-wait", "600"], None, "jage build (the edited NativeAOT client)")
        edited_clients.insert(0, ("refused-aot", lambda: built_client("refused-aot", os.path.join(OUT, "client-edited"), port)))
    for tag, make in edited_clients:
        p, log = make()
        if tag == "refused-aot":
            edited_id = identity(p, log, "the edited NativeAOT client")
            if edited_id[2] == server_id[2] or edited_id[0] == aot_id[0] or edited_id != manifest_identity(os.path.join(OUT, "client-edited")):
                fail("after one comment line the client reads " + str(edited_id) + ": a new code id and a new build id expected")
        line = refused(p, log, "the edited client " + tag + " refused")
        if line.group(1) != edited or line.group(2) != sources[:16]:
            fail(tag + "'s line names " + line.group(1) + " and the server's " + line.group(2) + ", not " + edited + " and the manifest code " + sources[:16])
    if "runs other game code (code " + edited + " against this server's " + sources[:16] not in read(slog):
        fail("the built server's log does not name both codes")
    stop_all()

    # the built server's own --accept-code and --accept-build reach its server world: the start says so and the edited client joins
    other_build = "0123456789ab"
    server2, slog2, port2 = built_server("server-accept", ["--accept-code", edited, "--accept-build", other_build])
    wait_for(server2, slog2, r"this server admits clients of code " + edited + " beside its own " + sources[:16] + r" \(--accept-code\)", "the --accept-code start line")
    wait_for(server2, slog2, r"this server admits clients of engine build " + other_build + r" beside its own [0-9a-f]{12} \(--accept-build\)", "the --accept-build start line")
    accepted, aclog = built_client("accepted", os.path.join(OUT, "client-edited"), port2) if CLIENTS else client("accepted", port2)
    joined(accepted, aclog, "the edited client admitted by --accept-code")
    wait_for(server2, slog2, r"connection \d+ runs code " + edited + ", admitted by --accept-code", "the server's admitted line")
    stop_all()
    if not CLIENTS:
        # the server build's own executable without --server is no server: --accept-code is a usage error there too
        _, server_exe = layout_of(os.path.join(OUT, "server"))
        r = subprocess.run([server_exe, "--headless", "--accept-code", edited], capture_output=True, text=True, env=environment("usage"), timeout=left())
        if r.returncode != 2 or "--accept-code and --accept-build belong to a server" not in r.stdout + r.stderr:
            fail("the server build without --server and with --accept-code exits " + str(r.returncode) + ":\n" + r.stdout + r.stderr)
        print("player.built_version (server): player.code " + sources[:16] + " in the built IL server; a headless jage play client of the tree joined; after one line "
              + edited + " it was refused with both codes; --accept-code and --accept-build reached the built server and admitted the edited client; "
              "the server build without --server refuses --accept-code")
        return

    # a built client has no server: both options are a usage error
    _, client_exe = layout_of(os.path.join(OUT, "client"))
    for option, value in (("--accept-code", edited), ("--accept-build", other_build)):
        r = subprocess.run([client_exe, "--headless", option, value], capture_output=True, text=True, env=environment("usage"), timeout=left())
        if r.returncode != 2 or "--accept-code and --accept-build belong to a server" not in r.stdout + r.stderr:
            fail("a built client with " + option + " exits " + str(r.returncode) + ":\n" + r.stdout + r.stderr)
    print("player.built_version: player.code " + sources[:16] + " in the server and the NativeAOT client; that client and a source-run one joined; after one line "
          + edited + " refused in both kinds; --accept-code and --accept-build reached the built server and admitted the edited client; a built client refuses both")


ONLINE = "HostedOnline5e1d"


def online_mark(version):
    return "hosted-online-directory-5e1d-" + str(version)


def holds(folder, text):
    """The files below folder whose bytes hold text, as UTF-8 or as UTF-16 (a .NET string literal in a NativeAOT library)."""
    found = []
    needles = (text.encode("utf-8"), text.encode("utf-16-le"))
    for base, _, names in os.walk(folder):
        for name in names:
            path = os.path.join(base, name)
            with open(path, "rb") as f:
                data = f.read()
            if any(n in data for n in needles):
                found.append(os.path.relpath(path, folder))
    return found


def role_project(role, assembly):
    global OUT, CLIENTS, KEY, NAME, GAME, DEADLINE
    DEADLINE = time.monotonic() + 1200
    CLIENTS = True
    OUT = os.path.join(ROOT, role + "-only-project")
    if os.path.isdir(OUT):
        shutil.rmtree(OUT)
    os.makedirs(OUT)
    KEY = secrets.token_hex(32)
    NAME = "HostedGame" + role.title() + "Only"
    GAME = os.path.join(OUT, "game")
    copy_project(PROJECT, GAME)
    shader_seed.take(GAME, PLATFORM)
    with open(os.path.join(GAME, "project.json"), encoding="utf-8") as f:
        pj = json.load(f)
    pj["name"] = NAME
    pj.setdefault("settings", {}).setdefault("player", {})["bundle_identifier"] = "de.silentfuture.jage-test.hosted-game-" + role + "-only"
    with open(os.path.join(GAME, "project.json"), "w", encoding="utf-8") as f:
        json.dump(pj, f, indent=2)
        f.write("\n")
    folder = os.path.join(GAME, "assemblies", assembly)
    os.makedirs(folder)
    with open(os.path.join(folder, assembly + ".csproj"), "w", encoding="utf-8") as f:
        f.write('<Project Sdk="Microsoft.NET.Sdk">\n  <PropertyGroup><AssemblyName>' + assembly + '</AssemblyName></PropertyGroup>\n'
                '  <Import Project="$(JageCSharpDir)Jage.Game.targets" />\n</Project>\n')

    entry = os.path.join(GAME, "source", "HostedGame.csproj")
    with open(entry, encoding="utf-8") as f:
        text = f.read()
    imports = '  <Import Project="$(JageCSharpDir)Jage.Game.targets" />'
    if imports not in text:
        fail("the hosted game's project file has no import of Jage.Game.targets to put the reference before")
    with open(entry, "w", encoding="utf-8") as f:
        f.write(text.replace(imports, '  <ItemGroup><ProjectReference Include="../assemblies/' + assembly + '/' + assembly + '.csproj" JageRole="' + role + '" /></ItemGroup>\n' + imports))
    game_cs = os.path.join(GAME, "source", "Game.cs")
    with open(game_cs, encoding="utf-8") as f:
        text = f.read()
    register = "NetWorlds.SetInstaller(Install);"
    if register not in text:
        fail("the hosted game has no installer in Setup")
    # Give the offscreen client a camera so every warning can fail a clean join.
    setup = "\n#if !JAGE_SERVER\n            var camera = game.World.Create<Transform, LocalToWorld, Camera>();\n"
    setup += "            game.World.Get<Camera>(camera).clear_flags = CameraClearFlags.SolidColor;\n"
    if role == "client":
        setup += '            Log.Info("hostedgame", global::' + assembly + '.Report.Name());\n'
    with open(game_cs, "w", encoding="utf-8") as f:
        f.write(text.replace(register, register + setup + "#endif", 1))
    return folder, game_cs


def check_role_join(process, log, server_log):
    joined(process, log, "the NativeAOT client of the same tree in game")
    client_text, server_text = read(log), read(server_log)
    if "server: admitted account 1 character 11" not in server_text or "client Anne: every expected captain traded" not in client_text or process.returncode:
        fail("the server did not admit Anne or the client did not finish its trade")
    for line in ("[warning]", "VersionMismatch", "version-mismatch", "--accept-code"):
        if line in server_text or line in client_text:
            fail("unexpected '" + line + "' joining a server of the same tree")


def server_only_phase():
    """A server-only project (JageRole="server" on the entry's ProjectReference, manual 39, "Projects limited to one role"): the client package of
    the tree holds none of its code and joins the built server of the same tree without --accept-code and without a warning; after a
    one-line change in the server-only project the rebuilt server keeps its code and admits the old client; after one line in shared code
    it refuses that client with VersionMismatch."""
    online, game_cs = role_project("server", ONLINE)

    def write_online(version):
        with open(os.path.join(online, "Directory.cs"), "w", encoding="utf-8") as f:
            f.write("namespace " + ONLINE + " { public static class Directory { public static string Name() => \"" + online_mark(version) + "\"; } }\n")

    write_online(1)
    with open(game_cs, encoding="utf-8") as f:
        text = f.read()
    listening = 'Log.Info("hostedgame", $"server: listening on UDP port {l.port}");'
    if listening not in text:
        fail("the hosted game's Game.cs has no listening line to call the server-only project after")
    with open(game_cs, "w", encoding="utf-8") as f:
        f.write(text.replace(listening, listening + '\n#if JAGE_SERVER\n                Log.Info("hostedgame", $"server: online {(global::' + ONLINE + '.Directory.Name())}");\n#endif', 1))

    client_json = run([JAGE, "script", "build", GAME], None, "jage script build")
    server_json = run([JAGE, "script", "build", GAME, "--server"], None, "jage script build --server")
    sources = re.search(r'"sources": "([0-9a-f]{64})"', client_json)
    server_sources = re.search(r'"sources": "([0-9a-f]{64})"', server_json)
    own = re.search(r'"server_sources": "([0-9a-f]{64})"', server_json)
    if not sources or not server_sources or server_sources.group(1) != sources.group(1) or not own or own.group(1) == sources.group(1):
        fail("the client's and the server's sources hashes differ or the server names no sources of its own:\n" + client_json + server_json)
    sources = sources.group(1)
    run([JAGE, "build", GAME, "--platform", PLATFORM, "--out", os.path.join(OUT, "server"), "--server", "--lock-wait", "600"], None, "jage build --server")
    run([JAGE, "build", GAME, "--platform", PLATFORM, "--out", os.path.join(OUT, "client"), "--lock-wait", "600"], None, "jage build (NativeAOT client)")
    shader_seed.keep(GAME, PLATFORM)
    for folder in ("server", "client"):
        if manifest_code(os.path.join(OUT, folder)) != sources:
            fail("player.code of the " + folder + " " + manifest_code(os.path.join(OUT, folder)) + " is not the client's sources hash " + sources)
    server_layout, _ = layout_of(os.path.join(OUT, "server"))
    if not os.path.isfile(os.path.join(server_layout, "csharp", ONLINE + ".dll")):
        fail("the server build does not ship csharp/" + ONLINE + ".dll")
    # the NativeAOT library's inputs: the client assembly's .deps.json names every assembly the shell roots, and none of the server-only project
    deps = os.path.join(GAME, "cache", "code", "csharp", "out", "HostedGame", "Release", "net10.0", "HostedGame.deps.json")
    with open(deps, encoding="utf-8") as f:
        deps_text = f.read()
    if '"HostedGame' not in deps_text or ONLINE in deps_text:
        fail("the client's " + deps + " does not name the game or names the server-only assembly " + ONLINE)
    # the client package: a rooted assembly keeps its name and namespace as metadata; neither is anywhere, while shared code's literal is
    leaked = holds(os.path.join(OUT, "client"), ONLINE)
    if leaked:
        fail("the client package holds the server-only assembly's name " + ONLINE + " in " + ", ".join(leaked))
    if not holds(os.path.join(OUT, "client"), "identity: build"):
        fail("the client package holds no string of the shared code: the scan reads nothing")

    def clean_join(tag, folder, version):
        server, slog, port = built_server(tag, [], folder)
        wait_for(server, slog, "server: online " + online_mark(version), "the built server " + tag + " calls its server-only project")
        aot, aotlog = built_client(tag + "-client", os.path.join(OUT, "client"), port)
        check_role_join(aot, aotlog, slog)
        stop_all()

    clean_join("server", "server", 1)
    # one line in the server-only project: a new server, the same code, the old client still joins
    write_online(2)
    run([JAGE, "build", GAME, "--platform", PLATFORM, "--out", os.path.join(OUT, "server-online"), "--server", "--lock-wait", "600"], None, "jage build --server after a server-only change")
    if manifest_code(os.path.join(OUT, "server-online")) != sources:
        fail("a server-only change moved the server's player.code to " + manifest_code(os.path.join(OUT, "server-online")))
    clean_join("server-online", "server-online", 2)
    # one line in shared code: the server's code moves, and the old client is refused with both codes
    with open(game_cs, "a", encoding="utf-8") as f:
        f.write("// one more line\n")
    run([JAGE, "build", GAME, "--platform", PLATFORM, "--out", os.path.join(OUT, "server-shared"), "--server", "--lock-wait", "600"], None, "jage build --server after a shared change")
    shared = manifest_code(os.path.join(OUT, "server-shared"))
    if len(shared) != 64 or shared == sources:
        fail("a shared change left the server's player.code at " + shared)
    server, slog, port = built_server("server-shared", [], "server-shared")
    old, oldlog = built_client("old-client", os.path.join(OUT, "client"), port)
    line = refused(old, oldlog, "the old client refused by the server of the changed shared code")
    if line.group(1) != sources[:16] or line.group(2) != shared[:16]:
        fail("the refused client names " + line.group(1) + " and the server's " + line.group(2) + ", not " + sources[:16] + " and " + shared[:16])
    stop_all()
    print("player.built_version (server-only project): client and server send " + sources[:16] + ", the client package and its .deps.json hold no name of " + ONLINE + ", "
          "the client joined; after a server-only change it joined the rebuilt server; after a shared change it was refused by " + shared[:16])


def client_only_phase():
    """A cold server build derives the client's code without shipping the client's assembly."""
    reports = "HostedReports7a3d"
    folder, _ = role_project("client", reports)
    source = os.path.join(folder, "Report.cs")
    with open(source, "w", encoding="utf-8") as f:
        f.write('namespace ' + reports + ' { public static class Report { public static string Name() => "report-7a3d"; } }\n')

    server_dir, client_dir = os.path.join(OUT, "server"), os.path.join(OUT, "client")
    build = [JAGE, "build", GAME, "--platform", PLATFORM, "--lock-wait", "600", "--out"]
    run(build + [server_dir, "--server"], None, "build the IL server first")
    layout, _ = layout_of(server_dir)
    leaked = holds(server_dir, reports)
    if os.path.isfile(os.path.join(layout, "csharp", reports + ".dll")) or leaked:
        fail("the server ships the client-only assembly " + reports + " in " + ", ".join(leaked))
    run(build + [client_dir], None, "build the NativeAOT client")
    shader_seed.keep(GAME, PLATFORM)
    sources = manifest_code(client_dir)
    if not re.fullmatch("[0-9a-f]{64}", sources) or manifest_code(server_dir) != sources:
        fail("the server and client manifests differ or have no code")
    if not holds(client_dir, reports):
        fail("the client package does not contain " + reports)
    _, slog, port = built_server("server", [])
    aot, alog = built_client("client", client_dir, port)
    check_role_join(aot, alog, slog)
    if "hostedgame: report-7a3d" not in read(alog):
        fail("the NativeAOT client did not call its client-only assembly")
    stop_all()

    with open(source, "a", encoding="utf-8") as f:
        f.write("// one more line\n")
    edited = os.path.join(OUT, "server-edited")
    run(build + [edited, "--server"], None, "rebuild the server after a client-only edit")
    changed = manifest_code(edited)
    if not re.fullmatch("[0-9a-f]{64}", changed) or changed == sources:
        fail("a client-only change left the server's code at " + changed)
    _, _, port = built_server("edited", [], "server-edited")
    old, log = built_client("old-client", client_dir, port)
    line = refused(old, log, "the client from before the client-only edit refused")
    if line.groups() != (sources[:16], changed[:16]):
        fail("the refusal does not name both codes")
    stop_all()
    print("player.built_version (client-only project): only the client ships and calls " + reports + ", joined at " + sources[:16] +
          ", refused after the client-only edit at " + changed[:16])


if HOLD_SERVER:
    hold_server_child(sys.argv[2], sys.argv[3], sys.argv[4])
    sys.exit(0)
if MODE not in ("both", "server"):
    print("player.built_version: the mode is both or server, not " + MODE)
    sys.exit(2)
if os.path.isdir(ROOT):
    shutil.rmtree(ROOT)
os.makedirs(ROOT)
if MODE == "both":
    phase(True)
    server_only_phase()
    client_only_phase()
phase(False)
