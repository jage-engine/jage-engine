#!/usr/bin/env python3
"""player.client_present: a dedicated server (`jage serve`) and an offscreen `jage play` C# client with zero render-texture code:
1. Default rule: the joined client world with an active camera is presented and its `--screenshot` shows the replicated ghost's mesh
   exposing identically to the same scene drawn directly in the host world.
2. `Player.Present(World.Default)` overrides the default and presents the host world even while the joined client has an active camera.
3. A joined client world without a camera falls back to presenting the host world.
4. `--present host` overrides the default from the command line without changing game code.
Usage: client_present.py <jage> <out>."""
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
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from child_stop import start_child, stop_children  # noqa: E402
from graphics_device import device_declared  # noqa: E402
from png_pixels import read_png_rgba  # noqa: E402

JAGE, OUT = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
DEADLINE = time.monotonic() + 1000  # the run's hang deadline
TAG = hashlib.sha1(OUT.encode()).hexdigest()[:8]
running = []


def left():
    return max(1.0, DEADLINE - time.monotonic())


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
    print("player.client_present: " + message)
    if os.path.isdir(OUT):
        for name in sorted(os.listdir(OUT)):
            if name.endswith((".log", ".out", ".err")):
                with open(os.path.join(OUT, name), encoding="utf-8", errors="replace") as f:
                    print("--- " + name + "\n" + "".join(f.readlines()[-40:]))
        for home in sorted(os.listdir(OUT)):
            if home.startswith("home-"):
                for root, _, files in os.walk(os.path.join(OUT, home)):
                    if "player.log" in files:
                        with open(os.path.join(root, "player.log"), encoding="utf-8", errors="replace") as f:
                            print("--- " + home + " player.log\n" + "".join(f.readlines()[-40:]))
    sys.exit(1)


def pixel(rgba, w, x, y):
    i = (y * w + x) * 4
    return rgba[i], rgba[i + 1], rgba[i + 2]


def run_cmd(args, env, timeout, what):
    p = start_child(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
    running.append(p)
    try:
        out, err = p.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        stop_all()
        out, err = p.communicate()
        fail(what + " did not end before the run's hang deadline\n--- its stdout\n" + "\n".join(out.splitlines()[-40:]) + "\n--- its stderr\n" + "\n".join(err.splitlines()[-40:]))
    return subprocess.CompletedProcess(args, p.returncode, out, err)


def environment(tag, key):
    h = os.path.join(OUT, "home-" + tag)
    os.makedirs(h, exist_ok=True)
    env = dict(os.environ, JAGE_TOKEN_KEY=key, JAGE_TOKEN_KEY_ID="1", CI="1", JAGE_BATCH="1")
    # one user cache below OUT for every process: the shaders a cold start compiles are compiled once
    env["JAGE_USER_CACHE_DIR"] = os.path.join(OUT, "cache")
    env.pop("JAGE_USER_DATA_DIR", None)
    env.update(HOME=h, XDG_DATA_HOME=os.path.join(h, "data"), XDG_CACHE_HOME=os.path.join(h, "cache"),
               APPDATA=os.path.join(h, "roaming"), LOCALAPPDATA=os.path.join(h, "local"))
    return env


def log_path(tag, app_name, role):
    # each process writes its role's folder below the product's user data (manual 04, "Role folders")
    h = os.path.join(OUT, "home-" + tag)
    if os.name == "nt":
        return os.path.join(h, "roaming", app_name, role, "player.log")
    if sys.platform == "darwin":
        return os.path.join(h, "Library", "Application Support", app_name, role, "player.log")
    return os.path.join(h, "data", app_name, role, "player.log")


def read_text(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def wait_for(proc, log, pattern, what):
    deadline = time.monotonic() + left()
    while time.monotonic() < deadline:
        m = re.search(pattern, read_text(log))
        if m:
            return m
        if proc.poll() is not None:
            fail(what + f": exited {proc.returncode} before log matched")
        time.sleep(0.05)
    fail(what + ": not in its log before the run's hang deadline")


GAME_CS = r"""using System;
using System.Globalization;
using System.IO;
using Jage;
using Jage.Components;
using Jage.Collections;
#if !JAGE_SERVER
using Jage.Rendering;
#endif

[assembly: Jage.Game(typeof(ClientPresent.App))]

namespace ClientPresent
{
    [Component("ClientPresent.Beacon")]
    public partial struct Beacon
    {
        [Replicated] public int Kind;
    }

    public sealed class App : IGame
    {
        internal static string Mode = "default";
        internal static World HostWorld;
#if !JAGE_SERVER
        internal static World ClientWorld;
        internal static bool MeshBuilt;
        internal static ulong MeshId;
        internal static ulong MatId;
#endif

        public void Setup(GameSetup game)
        {
            global::Jage.Generated.Types.Register();
            if (game.IsReload) return;
            HostWorld = game.World;
            string[] args = Application.CommandLineArgs;
            Mode = SessionBootstrap.Arg(args, "--mode") ?? "default";
            NetWorlds.SetInstaller(Install);

            if (SessionBootstrap.Flag(args, "--server"))
            {
                var srv = NetWorlds.CreateServer("server");
                ushort port = NetWorlds.Listen(srv, "udp://127.0.0.1:0");
                Log.Info("cp", $"server listening on port {port}");
                return;
            }
#if !JAGE_SERVER
            if (Mode == "host-same")
            {
                EnsureVisuals();
                AddCamera(HostWorld, 0.05f, 0.75f, 0.10f, 3.0f, true);
                AddLight(HostWorld);
                var e = HostWorld.Create<Transform, LocalToWorld, MeshRenderer>();
                HostWorld.Set(e, new Transform { position = new Vec3(0, 0, 0), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
                ref var mr = ref HostWorld.Get<MeshRenderer>(e);
                mr.mesh = new AssetRef { id = MeshId };
                mr.material = new AssetRef { id = MatId };
                game.Add(new Shooter(false, args));
                return;
            }

            // Host world clears blue with no meshes.
            AddCamera(HostWorld, 0.05f, 0.15f, 0.85f, 5.0f, false);

            if (SessionBootstrap.Arg(args, "--connect") is { } endpoint)
            {
                EnsureVisuals();
                ClientWorld = NetWorlds.CreateClient("client");
                if (Mode != "no-camera")
                {
                    AddCamera(ClientWorld, 0.05f, 0.75f, 0.10f, 3.0f, true);
                    AddLight(ClientWorld);
                }
                if (Mode == "override-host")
                {
                    Player.Present(HostWorld);
                    Log.Info("cp", $"override presented_is_host={Player.Presented == HostWorld}");
                }
                string? ticket = Sessions.IssueTicket(endpoint, new NetTicket { account = 1, character = 1 });
                bool ok = Sessions.Join(ClientWorld, endpoint, ticket);
                Log.Info("cp", $"client join started={ok} mode={Mode}");
                game.Add(new Shooter(true, args));
            }
#endif
        }

#if !JAGE_SERVER
        static void EnsureVisuals()
        {
            if (MeshBuilt) return;
            MeshBuilt = true;
            var mesh = new Mesh("beacon-quad");
            mesh.SetVertices(new[] { new Vec3(-1, -1, 0), new Vec3(1, -1, 0), new Vec3(1, 1, 0), new Vec3(-1, 1, 0) });
            mesh.SetNormals(new[] { new Vec3(0, 0, 1), new Vec3(0, 0, 1), new Vec3(0, 0, 1), new Vec3(0, 0, 1) });
            mesh.SetUVs(0, new[] { new Vec2(0, 0), new Vec2(1, 0), new Vec2(1, 1), new Vec2(0, 1) });
            mesh.SetTriangles(new[] { 0, 1, 2, 0, 2, 3, 0, 2, 1, 0, 3, 2 });
            mesh.RecalculateBounds();
            var mat = new Material("Lit");
            mat.SetColor("_BaseColor", new Color(0.95f, 0.45f, 0.05f, 1.0f));
            MeshId = mesh.Id;
            MatId = mat.Id;
        }

        static void AddCamera(World w, float r, float g, float b, float z, bool post)
        {
            var cam = w.Create<Transform, LocalToWorld, Camera>();
            w.Set(cam, new Transform { position = new Vec3(0, 0, z), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
            ref var c = ref w.Get<Camera>(cam);
            c.fov = 60.0f;
            c.near_plane = 0.1f;
            c.far_plane = 50.0f;
            c.clear_flags = CameraClearFlags.SolidColor;
            c.clear_color = new Color(r, g, b, 1.0f);
            c.main = true;
            c.post_processing = post;
        }

        static void AddLight(World w)
        {
            var l = w.Create<Transform, LocalToWorld, Light>();
            w.Set(l, new Transform { position = new Vec3(0, 2, 4), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
            ref var ld = ref w.Get<Light>(l);
            ld.kind = LightKind.Directional;
            ld.color = new Color(1, 1, 1, 1);
            ld.intensity = 100000.0f;
        }
#endif

        static void Install(GameSetup setup, NetRole role)
        {
            var w = setup.World;
            var prefab = w.Create<Transform, LocalToWorld, Beacon>();
            w.Set(prefab, new Transform { position = new Vec3(0, 0, 0), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
            w.Set(prefab, new Beacon { Kind = 1 });
            w.Add<NetAlwaysRelevant>(prefab);
#if !JAGE_SERVER
            if (role == NetRole.Client)
            {
                EnsureVisuals();
                w.Add<MeshRenderer>(prefab);
                ref var mr = ref w.Get<MeshRenderer>(prefab);
                mr.mesh = new AssetRef { id = MeshId };
                mr.material = new AssetRef { id = MatId };
            }
#endif
            NetGhosts.RegisterPrefab(w, prefab, new NetGhostConfig
            {
                Name = "cp.beacon",
                Importance = 1,
                SupportedModes = NetGhostModes.All,
                DefaultMode = NetGhostMode.Interpolated
            });
            if (role == NetRole.Server)
            {
                NetGhosts.Spawn(w, "cp.beacon", 0);
            }
            else
            {
                setup.Add(new ClientGoInGame());
            }
        }
    }

    public sealed class ClientGoInGame : ISystem
    {
        World _w;
        bool _inGame;
        public void Declare(SystemBuilder b) => b.Name("cp.go_in_game").Group(SystemGroup.Simulation);
        public void OnCreate(World w) => _w = w;
        public void OnUpdate(ref SystemContext ctx)
        {
            if (_inGame) return;
            using var q = _w.Query<NetConnection>();
            using var ents = q.CollectEntities(Allocator.Temp);
            foreach (var c in ents.AsSpan())
            {
                if (_w.Read<NetConnection>(c).state == NetLinkState.Connected)
                {
                    _w.Add<NetInGame>(c);
                    _inGame = true;
                    Log.Info("cp", "client in game");
                }
            }
        }
    }

#if !JAGE_SERVER
    // quits with the first picture that is whole: like the one before it, with the object where it has to be; content arrives in a later frame
    public sealed class Shooter : ISystem
    {
        const double Limit = 120;
        readonly bool _joins, _shows;
        readonly string _path;
        int _frames, _seen = -1;
        double _since;
        ScreenCaptureRequest? _shot;
        byte[]? _last;
        bool _done;
        public Shooter(bool joins, string[] args)
        {
            _joins = joins;
            _shows = SessionBootstrap.Flag(args, "--shows-object");
            _path = SessionBootstrap.Arg(args, "--shot") ?? "shot.png";
        }
        public void Declare(SystemBuilder b) => b.Name("cp.shooter").Group(SystemGroup.Presentation);
        public void OnUpdate(ref SystemContext ctx)
        {
            if (_done) return;
            ++_frames;
            if (_seen < 0)
            {
                if (_joins)
                {
                    using var q = App.ClientWorld.Query<Beacon>();
                    using var ents = q.CollectEntities(Allocator.Temp);
                    if (ents.Length == 0) return;
                    Log.Info("cp", $"ghost seen presented_is_client={Player.Presented == App.ClientWorld} presented_is_host={Player.Presented == App.HostWorld}");
                }
                _seen = _frames;
                _since = Application.RealtimeSinceStartup;
            }
            if (_frames < 60) return;
            if (_shot == null) { _shot = Images.CaptureScreenBytes(); return; }
            if (!_shot.IsDone) return;
            if (_shot.HasError || _shot.Bytes == null) { _done = true; Log.Error("cp", "screen capture failed"); Application.Quit(3); return; }
            bool whole = Same(_shot.Bytes, _last) && (!_shows || Shows(_shot.Bytes, _shot.Width, _shot.Height));
            if (!whole && Application.RealtimeSinceStartup - _since < Limit) { _last = _shot.Bytes; _shot = null; return; }
            _done = true;
            if (!whole) Log.Warning("cp", $"the picture was not whole after {Limit} s");
            Write(_path, _shot.Bytes, _shot.Width, _shot.Height);
            Log.Info("cp", $"picture at frame {_frames}, ghost from frame {_seen}");
            Application.Quit(0);
        }

        static bool Same(byte[] now, byte[]? before)
        {
            if (before == null || before.Length != now.Length) return false;
            for (int i = 0; i < now.Length; ++i) if (Math.Abs(now[i] - before[i]) > 2) return false;
            return true;
        }

        static bool Shows(byte[] rgba, int w, int h)
        {
            int at = (h / 2 * w + w / 2) * 4;
            return rgba[at] > 140 && rgba[at] > rgba[at + 2] + 60;
        }

        static void Write(string path, byte[] top_down, int w, int h)
        {
            int row = w * 4;
            var up = new byte[row * h];
            for (int y = 0; y < h; ++y) Array.Copy(top_down, y * row, up, (h - 1 - y) * row, row);
            File.WriteAllBytes(path, Images.EncodePngBottomUp(up, w, h));
        }
    }
#endif
}
"""

CSPROJ = """<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <AssemblyName>ClientPresent</AssemblyName>
    <RootNamespace>ClientPresent</RootNamespace>
    <IsAotCompatible>true</IsAotCompatible>
  </PropertyGroup>
  <Import Project="$(JageCSharpDir)Jage.Game.targets" />
</Project>
"""


def make_project(path, name):
    os.makedirs(os.path.join(path, "scenes", "main"), exist_ok=True)
    os.makedirs(os.path.join(path, "source"), exist_ok=True)
    with open(os.path.join(path, "project.json"), "w", encoding="utf-8") as f:
        json.dump({
            "format": "jage-project",
            "version": 1,
            "name": name,
            "documents": [{"name": "main", "kind": "scene", "path": "scenes/main", "boot": True, "persistent": False}],
            "settings": {"default_licence": "proprietary"},
            "profiles": [{"name": "desktop", "settings": {}}, {"name": "server", "settings": {}}]
        }, f, indent=2)
    with open(os.path.join(path, "scenes", "main", "scene.json"), "w", encoding="utf-8") as f:
        json.dump({"format": "jage-scene", "version": 1, "name": "main", "entities": []}, f)
    with open(os.path.join(path, "source", "ClientPresent.csproj"), "w", encoding="utf-8") as f:
        f.write(CSPROJ)
    with open(os.path.join(path, "source", "Game.cs"), "w", encoding="utf-8") as f:
        f.write(GAME_CS)


if os.path.isdir(OUT):
    shutil.rmtree(OUT)
os.makedirs(OUT)

KEY = secrets.token_hex(32)
SRV_NAME = "ClientPresentSrv" + TAG
CLI_NAME = "ClientPresentCli" + TAG
SRV_DIR = os.path.join(OUT, "server")
CLI_DIR = os.path.join(OUT, "client")
make_project(SRV_DIR, SRV_NAME)
make_project(CLI_DIR, CLI_NAME)

for proj, extra in ((SRV_DIR, ("--server",)), (CLI_DIR, ())):
    r = run_cmd([JAGE, "script", "build", proj, *extra], environment("build", KEY), left(), "jage script build " + proj)
    if r.returncode != 0:
        fail(f"jage script build {proj} exited {r.returncode}:\n{r.stdout}\n{r.stderr}")

# the probe's start compiles the shaders into the shared cache, bounded by the run's deadline
probe = run_cmd([JAGE, "play", CLI_DIR, "--offscreen", "--frames", "1", "--size", "64x64", "--low-dpi", "--no-splash", "--", "--mode", "host-same"],
                environment("probe", KEY), left(), "device probe")
if "no native graphics device" in probe.stdout + probe.stderr:
    if device_declared():
        fail("a graphics device is declared on this machine and none was made:\n" + probe.stdout + probe.stderr)
    print("no graphics device: player.client_present is not checked")
    sys.exit(77)
if probe.returncode != 0:
    fail(f"device probe exited {probe.returncode}:\n{probe.stdout}\n{probe.stderr}")

# Start dedicated server (`jage serve`) once for all client runs.
slog = log_path("server", SRV_NAME, "server")
if os.path.exists(slog):
    os.remove(slog)
with open(os.path.join(OUT, "server.out"), "w") as so, open(os.path.join(OUT, "server.err"), "w") as se:
    server = start_child([JAGE, "serve", SRV_DIR, "--", "--server"], stdout=so, stderr=se, env=environment("server", KEY))
running.append(server)
port = wait_for(server, slog, r"server listening on port (\d+)", "server listen").group(1)
endpoint = f"udp://127.0.0.1:{port}"


def run_client(tag, mode, extra_play=(), expect_connect=True, shows=False):
    shot = os.path.join(OUT, tag + ".png")
    # no frame count: the game takes its picture once its condition holds and quits (Shooter)
    cmd = [JAGE, "play", CLI_DIR, "--offscreen", "--size", "128x128", "--low-dpi", "--no-splash",
           "--json", *extra_play, "--", "--mode", mode, "--shot", shot]
    if expect_connect:
        cmd += ["--connect", endpoint]
    if shows:
        cmd += ["--shows-object"]
    r = run_cmd(cmd, environment(tag, KEY), left(), "client " + tag)
    with open(os.path.join(OUT, tag + ".out"), "w", encoding="utf-8") as f:
        f.write(r.stdout)
    with open(os.path.join(OUT, tag + ".err"), "w", encoding="utf-8") as f:
        f.write(r.stderr)
    if r.returncode != 0:
        fail(f"client {tag} exited {r.returncode}:\n{r.stdout}\n{r.stderr}")
    try:
        report, _ = json.JSONDecoder().raw_decode(r.stdout.lstrip())
    except ValueError:
        fail(f"client {tag} did not print JSON:\n{r.stdout}")
    if not os.path.exists(shot):
        fail(f"client {tag} wrote no screenshot at {shot}")
    w, h, rgba = read_png_rgba(shot)
    if (w, h) != (128, 128):
        fail(f"client {tag} screenshot size {w}x{h} != 128x128")
    log = read_text(log_path(tag, CLI_NAME, "client"))
    if expect_connect and "ghost seen" not in log:
        fail(f"client {tag} ended without the replicated ghost:\n{log}")
    return report, rgba, log


# 0. Direct host-world baseline with the exact same lit + post-processed scene.
host_same_rep, host_same_rgba, _ = run_client("host-same", "host-same", expect_connect=False, shows=True)

# 1. Default joined client with active camera and zero render-texture code: ghost mesh drawn, same exposure as host path.
def_rep, def_rgba, def_log = run_client("default", "default", shows=True)
dc = pixel(def_rgba, 128, 64, 64)
db = pixel(def_rgba, 128, 8, 8)
if def_rep.get("presented_world") != "client":
    fail(f"default presented_world={def_rep.get('presented_world')!r}, expected 'client'")
if "presented_is_client=True" not in def_log:
    fail("default client log did not report Player.Presented == ClientWorld")
if not (dc[0] > 140 and dc[0] > dc[2] + 60):
    fail(f"default client center pixel {dc} does not show the orange ghost mesh (corner={db})")
if not (db[1] > db[0] + 60 and db[1] > db[2] + 60):
    fail(f"default client corner pixel {db} does not show client camera green background")
if def_rgba != host_same_rgba:
    diffs = sum(1 for a, b in zip(def_rgba, host_same_rgba) if a != b)
    max_d = max(abs(a - b) for a, b in zip(def_rgba, host_same_rgba))
    if max_d > 2:
        fail(f"client exposure/post diverged from direct host path: {diffs} differing bytes, max diff {max_d}, client center={dc}, host center={pixel(host_same_rgba, 128, 64, 64)}")

# 2. Player.Present(World.Default) overrides the default while client still has an active camera.
ov_rep, ov_rgba, ov_log = run_client("override", "override-host")
oc = pixel(ov_rgba, 128, 64, 64)
if ov_rep.get("presented_world") != "host":
    fail(f"override presented_world={ov_rep.get('presented_world')!r}, expected 'host'")
if "presented_is_host=True" not in ov_log:
    fail("override log did not report Player.Presented == HostWorld")
if not (oc[2] > 180 and oc[0] < 80):
    fail(f"Player.Present(HostWorld) center pixel {oc} is not host blue")

# 3. Joined client world with no camera falls back to the host world.
nc_rep, nc_rgba, _ = run_client("nocam", "no-camera")
ncc = pixel(nc_rgba, 128, 64, 64)
if nc_rep.get("presented_world") != "host":
    fail(f"no-camera presented_world={nc_rep.get('presented_world')!r}, expected 'host'")
if not (ncc[2] > 180 and ncc[0] < 80):
    fail(f"no-camera center pixel {ncc} is not host blue")

# 4. CLI `--present host` overrides default without game code calling Player.Present.
cli_rep, cli_rgba, _ = run_client("cli-host", "default", extra_play=("--present", "host"))
cc = pixel(cli_rgba, 128, 64, 64)
if cli_rep.get("presented_world") != "host":
    fail(f"--present host presented_world={cli_rep.get('presented_world')!r}, expected 'host'")
if not (cc[2] > 180 and cc[0] < 80):
    fail(f"--present host center pixel {cc} is not host blue")

stop_all()
print(f"player.client_present: default client center={dc} corner={db} (matches direct host path), Player.Present override={oc}, no-camera={ncc}, --present host={cc}")
