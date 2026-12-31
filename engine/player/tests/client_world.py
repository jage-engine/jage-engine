#!/usr/bin/env python3
"""player.client_world: which world is streamed (manual 26, "Which world is streamed"). Two dedicated zones (`jage serve`) of one generated
world with terrain, their guests spawned ten chunks apart, and offscreen `jage play` clients whose own world is made with
NetWorlds.CreateClient; the game holds no code for the streaming but a camera that follows the own body.
1. shot: the joined world's --screenshot shows the terrain, on the fixed clock's one-frame change.
2. life: wall-clock frames. The rings come in over several frames with Application.WorldLoading set, the body stands on what a ray finds
   below it and is not corrected there, the host's world is empty meanwhile; another presented world without a source changes nothing; a
   zone switch in place keeps the old rings until the next zone's body spawns ten chunks away, and the state is set in that frame; leaving
   gives the host's world its chunks back; joining three more times ends alike.
A zone, the host's world and a joined world each name the streamed world from their first step on (manual 41, "The world a game stands in").
Usage: client_world.py <jage> <out>."""
import atexit
import base64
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
from project_copy import copy_project  # noqa: E402

JAGE, OUT = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
FIXTURES = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "assets", "tests", "fixtures", "model")
DEADLINE = time.monotonic() + 1000
TAG = hashlib.sha1(OUT.encode()).hexdigest()[:8]
KEY = secrets.token_hex(32)
NAME = "ClientWorld" + TAG
NEAR, FAR = "96,75,32", "736,75,32"  # chunks 1 and 11 of a row of twelve
running = []

GAME_CS = r"""using System;
using System.Globalization;
using Jage;
using Jage.Components;
using Jage.Collections;
#if !JAGE_SERVER
using Jage.Rendering;
#endif

[assembly: Jage.Game(typeof(ClientWorld.App))]

namespace ClientWorld
{
    public sealed class App : IGame
    {
        static Vec3 spawn;  // a zone holds the chunk of its --spawn; where a body stands there is the game's

        public void Setup(GameSetup game)
        {
            global::Jage.Generated.Types.Register();
            if (game.IsReload) return;
            NetWorlds.SetInstaller(Install);
            string[] args = Application.CommandLineArgs;
            if (ServerSettings.FromArguments(args) is { } server)
            {
                ServerSettings.Next = server;
                spawn = server.Spawn ?? default;
                NetWorlds.CreateServer(server.Name);
                return;
            }
#if !JAGE_SERVER
            Application.TargetFrameRate = 60;
            if (SessionBootstrap.Arg(args, "--near") != null) game.Add(new Driver(game.World, args));
#endif
        }

        static void Install(GameSetup setup, NetRole role)
        {
            var w = setup.World;
            var prefab = w.Create<Transform, LocalToWorld, CharacterMotor, CharacterCommand>();
            w.Set(prefab, new Transform { position = spawn, rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
            w.Add<NetActor>(prefab);
            w.Add<NetAutoCommandTarget>(prefab);
            w.Set(prefab, new NetAutoCommandTarget { enabled = true });
            NetGhosts.RegisterPrefab(w, prefab, new NetGhostConfig { Name = "cw.walker", Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.OwnerPredicted });
            if (role != NetRole.Server) return;
            w.Set(w.Create<NetPlayerPrefab>(), new NetPlayerPrefab { prefab = prefab });
            setup.Add(new Listening());
        }
    }

    public sealed class Listening : ISystem
    {
        World world;
        bool said, named;
        public void Declare(SystemBuilder b) => b.Name("cw.listening").Group(SystemGroup.Simulation);
        public void OnCreate(World w) => world = w;
        public void OnUpdate(ref SystemContext ctx)
        {
            if (!named)
            {
                named = true;
                var at = Scenes.Streamed(world);
                Log.Info("cw", $"first step in '{at.Name}' of '{at.Folder}'");
            }
            if (said || !world.TryGetSingleton<NetListening>(out var l)) return;
            said = true;
            Log.Info("cw", $"listening on port {l.port}");
        }
    }

#if !JAGE_SERVER
    // The whole run from the host's world: every frame looks at the state a loading screen reads and at the ground below the own body.
    public sealed class Driver : ISystem
    {
        enum Step { Home, Join, Stand, Preview, Passage, Arrive, Left, Done }
        readonly World home;
        readonly string near, far;
        readonly string? ticket;  // from outside, else the game issues its own
        readonly bool ownSource, still;
        readonly int rounds;
        Step step = Step.Home;
        World client, preview;
        Entity camera;
        int frames, round, loadingFrames, stood, bareFrames, earlyFrames, otherWorldFrames, lateFrames;
        float lastProgress = 1;
        bool progressBack;
        Vec3 oldPlace;
        ulong corrections;
        readonly System.Diagnostics.Stopwatch clock = System.Diagnostics.Stopwatch.StartNew();

        public Driver(World host, string[] args)
        {
            home = host;
            near = SessionBootstrap.Arg(args, "--near")!;
            far = SessionBootstrap.Arg(args, "--far") ?? "";
            ticket = SessionBootstrap.Arg(args, "--ticket");
            ownSource = SessionBootstrap.Flag(args, "--own-source");
            still = SessionBootstrap.Flag(args, "--still");
            rounds = int.Parse(SessionBootstrap.Arg(args, "--rounds") ?? "1", CultureInfo.InvariantCulture);
        }

        public void Declare(SystemBuilder b) => b.Name("cw.driver").Group(SystemGroup.Presentation);

        static bool Ground(World w, Vec3 at, out float y)
        {
            bool hit = Physics.Raycast(w, new Vec3(at.x, at.y + 1, at.z), new Vec3(0, -1, 0), 400, out var h);
            y = hit ? h.Point.y : float.NaN;
            return hit;
        }

        bool Own(out Entity body, out Vec3 at)
        {
            using var q = client.Query().With<NetOwnedLocally>().With<Transform>().Without<NetStandIn>().Build();
            using var found = q.CollectEntities(Allocator.Temp);
            body = found.Length > 0 ? found[0] : Entity.Null;
            at = found.Length > 0 ? client.Read<Transform>(body).position : default;
            return found.Length > 0;
        }

        void Follow(Vec3 at) => client.Get<Transform>(camera).position = new Vec3(at.x, at.y + 10, at.z + 12);

        void Join()
        {
            client = NetWorlds.CreateClient("client");
            camera = client.Create<Transform, LocalToWorld, Camera>();
            client.Set(camera, new Transform { position = new Vec3(96, 90, 44), rotation = new Quat(-0.34202014f, 0, 0, 0.9396926f), scale = new Vec3(1, 1, 1) });
            ref var c = ref client.Get<Camera>(camera);
            c.fov = 60;
            c.near_plane = 0.1f;
            c.far_plane = 500;
            c.clear_flags = CameraClearFlags.SolidColor;
            c.clear_color = new Color(0.05f, 0.15f, 0.85f, 1);
            c.main = true;
            c.post_processing = true;
            if (ownSource)
            {
                client.Add<StreamingSource>(camera);
                client.Set(camera, new StreamingSource { activate_radius = 1, load_radius = 2, target = SourceTarget.Activated, linger_s = 1 });
            }
            var sun = client.Create<Transform, LocalToWorld, Light>();
            client.Set(sun, new Transform { position = new Vec3(0, 2, 4), rotation = new Quat(-0.5f, 0, 0, 0.8660254f), scale = new Vec3(1, 1, 1) });
            ref var l = ref client.Get<Light>(sun);
            l.kind = LightKind.Directional;
            l.color = new Color(1, 1, 1, 1);
            l.intensity = 100000;
            bool ok = Sessions.Join(client, near, ticket ?? Sessions.IssueTicket(near, new NetTicket { account = 1, character = 1 }));
            Next(Step.Join);
            Log.Info("cw", $"join {round} started={ok} streamed='{Scenes.Streamed(client).Name}' ready={Scenes.Streamed(client).GroundReady}");
        }

        void Next(Step next)
        {
            step = next;
            frames = loadingFrames = stood = 0;
            lastProgress = 0;
        }

        static string N(float v) => v.ToString("0.###", CultureInfo.InvariantCulture);

        public void OnUpdate(ref SystemContext ctx)
        {
            if (step == Step.Done) return;
            if (clock.Elapsed.TotalSeconds > 200)
            {
                Log.Error("cw", $"stuck in {step}: loading={Application.WorldLoading} progress={N(Application.WorldLoadProgress)} presented_is_client={client.IsValid && Player.Presented == client}");
                step = Step.Done;
                Application.Quit(1);
                return;
            }
            ++frames;
            bool loading = Application.WorldLoading;
            if (loading)
            {
                ++loadingFrames;
                float now = Application.WorldLoadProgress;
                if (now < 0 || now > 1) progressBack = true;
                lastProgress = now;
            }
            switch (step)
            {
                case Step.Home:
                    if (loading) return;
                    Vec3 mid = new Vec3(384, 300, 32);
                    Log.Info("cw", $"home {round} ground={Ground(home, mid, out _)} frames={frames} loading_frames={loadingFrames} progress={N(Application.WorldLoadProgress)}");
                    if (round >= rounds) { Finish(); return; }
                    ++round;
                    Join();
                    return;
                case Step.Join:
                {
                    if (Player.Presented != client) return;
                    if (!Own(out var body, out var at)) { if (!loading) ++earlyFrames; return; }
                    Follow(at);
                    if (loading) { stood = 0; return; }
                    if (!Ground(client, at, out float y)) { ++bareFrames; return; }
                    stood = client.Read<CharacterMotor>(body).grounded ? stood + 1 : 0;
                    if (stood == 60) corrections = NetWorlds.Statistics(client).Corrections;
                    if (stood < 180) return;
                    ulong more = NetWorlds.Statistics(client).Corrections - corrections;
                    Log.Info("cw", $"stands {round} x={N(at.x)} feet_over_ground={N(at.y - y)} corrections={more} home_ground={Ground(home, new Vec3(384, 300, 32), out _)} loading_frames={loadingFrames} bare={bareFrames} early={earlyFrames}");
                    Log.Info("cw", $"streams {round} joined={Scenes.Streamed(client).GroundReady} host={Scenes.Streamed(home).GroundReady} name='{Scenes.Streamed(home).Name}'");
                    oldPlace = at;
                    if (still) { step = Step.Done; return; }
                    if (round == 1)
                    {
                        preview = World.CreateWorld();
                        var cam = preview.Create<Transform, LocalToWorld, Camera>();
                        preview.Set(cam, new Transform { position = new Vec3(0, 0, 3), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
                        preview.Get<Camera>(cam).main = true;
                        Player.Present(preview);
                        Next(Step.Preview);
                    }
                    else Leave();
                    return;
                }
                case Step.Preview:
                    if (!Ground(client, oldPlace, out _)) ++bareFrames;
                    if (frames != 30) { if (frames < 40) return; }
                    else
                    {
                        Log.Info("cw", $"preview loading_frames={loadingFrames} bare={bareFrames} presented={Player.Presented == preview}");
                        Player.Present(default);
                        preview.DestroyWorld();
                        return;
                    }
                    earlyFrames = 0;
                    bool ok = NetWorlds.SwitchServer(client, Convert.FromBase64String(Sessions.IssueTicket(far, new NetTicket { account = 1, character = 1 })!));
                    Log.Info("cw", $"switch started={ok}");
                    Next(Step.Passage);
                    return;
                case Step.Passage:
                {
                    if (Player.Presented != client) ++otherWorldFrames;
                    if (!Own(out _, out var at) || at.x < 600)
                    {
                        if (loading) ++earlyFrames;
                        if (!Ground(client, oldPlace, out _)) ++bareFrames;
                        return;
                    }
                    if (!loading) ++lateFrames;
                    Log.Info("cw", $"passage after {frames} frames: loading={loading} old_ground={Ground(client, oldPlace, out _)} bare={bareFrames} early={earlyFrames} other_world={otherWorldFrames}");
                    Follow(at);
                    Next(Step.Arrive);
                    return;
                }
                case Step.Arrive:
                {
                    if (Player.Presented != client) ++otherWorldFrames;
                    if (!Own(out var body, out var at)) return;
                    Follow(at);
                    if (loading) { stood = 0; return; }
                    if (!Ground(client, at, out float y)) { ++bareFrames; return; }
                    stood = client.Read<CharacterMotor>(body).grounded ? stood + 1 : 0;
                    if (stood < 60) return;
                    Log.Info("cw", $"arrived x={N(at.x)} feet_over_ground={N(at.y - y)} loading_frames={loadingFrames} bare={bareFrames} late={lateFrames} other_world={otherWorldFrames}");
                    Leave();
                    return;
                }
                case Step.Left:
                    step = Step.Home;
                    goto case Step.Home;
            }
        }

        void Leave()
        {
            NetWorlds.Destroy(client);
            client = default;
            Log.Info("cw", $"left {round} loading={Application.WorldLoading} presented_is_home={Player.Presented == home}");
            Next(Step.Left);
        }

        void Finish()
        {
            Log.Info("cw", $"done rounds={round} progress_out_of_range={progressBack}");
            step = Step.Done;
            Application.Quit(0);
        }
    }
#endif
}
"""

CSPROJ = """<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <AssemblyName>ClientWorld</AssemblyName>
    <RootNamespace>ClientWorld</RootNamespace>
    <IsAotCompatible>true</IsAotCompatible>
  </PropertyGroup>
  <Import Project="$(JageCSharpDir)Jage.Game.targets" />
</Project>
"""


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


def read_text(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def environment(tag):
    h = os.path.join(OUT, "home-" + tag)
    os.makedirs(h, exist_ok=True)
    env = dict(os.environ, JAGE_TOKEN_KEY=KEY, JAGE_TOKEN_KEY_ID="1", CI="1", JAGE_BATCH="1", JAGE_USER_CACHE_DIR=os.path.join(OUT, "cache"))
    env.pop("JAGE_USER_DATA_DIR", None)
    env.update(HOME=h, XDG_DATA_HOME=os.path.join(h, "data"), XDG_CACHE_HOME=os.path.join(h, "cache"), APPDATA=os.path.join(h, "roaming"), LOCALAPPDATA=os.path.join(h, "local"))
    return env


def log_path(tag):
    h, role = os.path.join(OUT, "home-" + tag), "server" if tag in ("near", "far") else "client"
    if os.name == "nt":
        return os.path.join(h, "roaming", NAME, role, "player.log")
    if sys.platform == "darwin":
        return os.path.join(h, "Library", "Application Support", NAME, role, "player.log")
    return os.path.join(h, "data", NAME, role, "player.log")


def fail(message):
    stop_all()
    print("player.client_world: " + message)
    for tag in ("near", "far", "shot", "life"):
        text = read_text(log_path(tag))
        if text:
            print("--- " + tag + "\n" + "\n".join(text.splitlines()[-40:]))
    sys.exit(1)


def run(args, tag, what):
    p = start_child(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=environment(tag))
    running.append(p)
    try:
        out, err = p.communicate(timeout=left())
    except subprocess.TimeoutExpired:
        fail(what + " did not end in time")
    if p.returncode != 0:
        fail(f"{what} exited {p.returncode}:\n{out[-3000:]}\n{err[-3000:]}")
    return out


def solid_png(path, rgba):
    import struct
    import zlib

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    side = 64
    raw = (b"\x00" + bytes(rgba) * side) * side
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", side, side, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw, 1)) + chunk(b"IEND", b""))


def make_world(path):
    run([JAGE, "scene", "generate", path, "--world", "12x1", "--cell", "64", "--distribution", "4,4,4,4", "--entities", "45", "--colliders", "2,2,2,2",
         "--collider-total", "23", "--terrain", "17", "--paint", "4", "--render", os.path.join(FIXTURES, "scene.glb"), "--render", os.path.join(FIXTURES, "crate_albedo.png"),
         "--render-copies", "1"], "tool", "jage scene generate")
    layers = os.path.join(path, "assets", "terrain_layers")
    os.makedirs(layers, exist_ok=True)
    table = []
    for i in range(4):
        solid_png(os.path.join(layers, f"a{i}.png"), (235, 110, 20, 255))
        solid_png(os.path.join(layers, f"n{i}.png"), (128, 128, 255, 255))
        table.append({"index": i, "albedo": f"a{i}.png", "normal": f"n{i}.png", "tile_size": 10.0})
    with open(os.path.join(layers, "layers.json"), "w", encoding="utf-8") as f:
        json.dump({"layers": table}, f)
    file = os.path.join(path, "project.json")
    with open(file, encoding="utf-8") as f:
        project = json.load(f)
    project["name"] = NAME
    project.setdefault("settings", {})["streaming"] = {"client": {"world": "world", "terrain_layers": "assets/terrain_layers/layers.json", "activate_radius": 1, "load_radius": 2}}
    with open(file, "w", encoding="utf-8") as f:
        json.dump(project, f, indent=2)
    source = os.path.join(path, "source")
    os.makedirs(source, exist_ok=True)
    for name, text in (("ClientWorld.csproj", CSPROJ), ("Game.cs", GAME_CS)):
        with open(os.path.join(source, name), "w", encoding="utf-8") as f:
            f.write(text)
    run([JAGE, "assets", "scan", "--project", path], "tool", "jage assets scan")


def serve(tag, spawn):
    with open(os.path.join(OUT, tag + ".out"), "w") as so, open(os.path.join(OUT, tag + ".err"), "w") as se:
        p = start_child([JAGE, "serve", SERVER, "--", "--server", tag, "--port", "0", "--project", SERVER, "--world", "world", "--spawn", spawn], stdout=so, stderr=se, env=environment(tag))
    running.append(p)
    while time.monotonic() < DEADLINE:
        m = re.search(r"listening on port (\d+)", read_text(log_path(tag)))
        if m:
            line(read_text(log_path(tag)), r"first step in 'world' of 'scenes/world'", f"the zone {tag} names its world")
            return "udp://127.0.0.1:" + m.group(1)
        if p.poll() is not None:
            fail(f"the zone {tag} exited {p.returncode} before it listened")
        time.sleep(0.05)
    fail(f"the zone {tag} did not listen")


def play(tag, play_args, game_args):
    out = run([JAGE, "play", CLIENT, "--offscreen", "--size", "320x180", "--low-dpi", "--no-splash", "--json", *play_args, "--", *game_args], tag, "client " + tag)
    report, _ = json.JSONDecoder().raw_decode(out[out.index("{"):])
    return report, read_text(log_path(tag))


def line(log, pattern, what):
    m = re.search(pattern, log)
    if not m:
        fail(what + ": no line '" + pattern + "'")
    return m


if os.path.isdir(OUT):
    shutil.rmtree(OUT)
os.makedirs(OUT)
SERVER, CLIENT = os.path.join(OUT, "server"), os.path.join(OUT, "client")
make_world(SERVER)
copy_project(SERVER, CLIENT)
run([JAGE, "script", "build", SERVER, "--server"], "tool", "jage script build of the server")
run([JAGE, "script", "build", CLIENT], "tool", "jage script build of the client")
probe = start_child([JAGE, "play", CLIENT, "--offscreen", "--frames", "2", "--size", "64x64", "--low-dpi", "--no-splash", "--"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=environment("tool"))
running.append(probe)
text, _ = probe.communicate(timeout=left())
if "no native graphics device" in text:
    if device_declared():
        fail("a graphics device is declared on this machine and none was made:\n" + text)
    print("no graphics device: player.client_world is not checked")
    sys.exit(77)
if probe.returncode != 0:
    fail(f"the start in the host's world exited {probe.returncode}:\n{text[-3000:]}")

near, far = serve("near", NEAR), serve("far", FAR)
# an empty cache builds its shaders in the first frames of the joined world, longer than a silent connection lives
play("warm", ["--frames", "240"], ["--near", near, "--still"])

# 1. the last frame's picture: terrain below the camera's horizon in the joined world, drawn by nothing the game did. A run with a picture makes
# every pipeline inside a frame, on a busy machine for longer than the 10 s of silence a connection lives: its ticket allows 120 s
shot, token = os.path.join(OUT, "shot.png"), os.path.join(OUT, "near.token")
run([JAGE, "net", "token", "--server", near.removeprefix("udp://"), "--key", "env:JAGE_TOKEN_KEY", "--key-id", "1", "--account", "1", "--character", "1", "--expire", "600", "--timeout", "120",
     "--out", token], "tool", "jage net token")
with open(token, "rb") as f:
    ticket = base64.b64encode(f.read()).decode()
report, log = play("shot", ["--frames", "900", "--screenshot", shot], ["--near", near, "--ticket", ticket, "--still"])
if report.get("presented_world") != "client" or report["streaming"]["world_changes"] != 1:
    fail(f"shot: presented {report.get('presented_world')}, {report['streaming']['world_changes']} changes of the streamed world")
line(log, r"stands 1 x=9\d", "shot")
w, h, rgba = read_png_rgba(shot)
terrain = sum(1 for i in range(0, len(rgba), 4) if rgba[i] > rgba[i + 2] + 40)
sky = sum(1 for i in range(0, len(rgba), 4) if rgba[i + 2] > rgba[i] + 40)
if terrain * 100 < w * h * 40:
    fail(f"shot: {terrain} of {w * h} pixels show the terrain, {sky} the clear colour")

# 2. the whole life of joined worlds on the wall clock, the rings around the camera's own source, then around the camera alone; a slow
# reader, for this small world's rings come in within a frame else
spread = []
for tag, extra in (("life", ["--own-source"]), ("life", [])):
    report, log = play(tag, ["--frames", "100000", "--stream-read-delay-ms", "100"], ["--near", near, "--far", far, "--rounds", "4", *extra])
    log = log[log.rindex("home 0 "):] if "home 0 " in log else log
    st = report["streaming"]
    for n in range(1, 5):
        m = line(log, rf"stands {n} x=9\d\S* feet_over_ground=(\S+) corrections=(\d+) home_ground=(\w+) loading_frames=(\d+) bare=(\d+) early=(\d+)", f"join {n}")
        if abs(float(m.group(1))) > 0.35 or m.group(2) != "0" or m.group(3) != "False" or int(m.group(4)) < 2 or m.group(5) != "0":
            fail(f"join {n} ({extra}): {m.group(0)}")
        line(log, rf"join {n} started=True streamed='world' ready=False", f"the joined world {n} names its streamed world")
        line(log, rf"streams {n} joined=True host=False name='world'", f"the ground of join {n}")
        line(log, rf"left {n} loading=True presented_is_home=True", f"leave {n}")
        line(log, rf"home {n} ground=True", f"home after {n}")
    line(log, r"preview loading_frames=0 bare=0 presented=True", "a presented world without a source")
    line(log, r"passage after \d+ frames: loading=True old_ground=True bare=0 early=0 other_world=0", "the passage")
    line(log, r"arrived x=73\d\S* feet_over_ground=\S+ loading_frames=\d+ bare=0 late=0 other_world=0", "the arrival")
    line(log, r"done rounds=4 progress_out_of_range=False", "the end")
    if st["world_changes"] != 8 or st["jumps"] < 1 or st["failures"] != 0:
        fail(f"{extra}: {st['world_changes']} changes of the streamed world, {st['jumps']} jumps, {st['failures']} failures")
    spread.append(f"{st['world_changes']} changes, {st['jumps']} jumps, longest frame of the streaming in one {st['load_frame_max_ns'] / 1e6:.1f} ms, {st['activated_peak']} chunks active at most")

stop_all()
print(f"player.client_world: {terrain * 100 // (w * h)} % terrain in the joined world's picture; own source: {spread[0]}; camera alone: {spread[1]}")
