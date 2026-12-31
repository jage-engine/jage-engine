using System;
using System.Collections.Generic;
using System.Globalization;
using System.Threading.Tasks;
using Jage;
using Jage.Components;
using Jage.Collections;

[assembly: Jage.Game(typeof(HostedGame.HostedGameApp))]

namespace HostedGame
{
    // The captain's ship: what the server replicates.
    [Component("HostedGame.Captain")]
    public partial struct Captain
    {
        [Replicated] public FixedString32Bytes Name;
        [Replicated] public int Gold;
        [Replicated] public int Cargo0;
        [Replicated] public int Cargo1;
        [Replicated] public int Cargo2;
        [Replicated] public int Cargo3;
        [Replicated] public int Trades;
        public int TicksAlive;
    }

    // The captain's helm: an input the client holds at a steady turn and throttle every tick, so its commands run the clock's slack loop.
    [Component("HostedGame.Helm")]
    public partial struct Helm
    {
        public float Turn;
        public float Throttle;
    }

    // The client's name, sent once it is in game.
    [Event("HostedGame.Hail", 1, Route = EventRoute.ClientToServer)]
    public partial struct Hail
    {
        public FixedString32Bytes Name;
    }

    // Server: jage serve <project> -- --server <name> --port <n>. Client: jage play <project> -- --connect udp://<host>:<port>
    // --name <captain> --account-id <n> --character-id <n> --expect <captain,captain> --seconds <limit> --helm-after <ticks> --frame-rate <fps>;
    // without --expect it plays until the limit, with --helm-after its ship takes inputs that many of its world's ticks after joining.
    public sealed class HostedGameApp : IGame
    {
        public static string Me = "";

        public void Setup(GameSetup game)
        {
            global::Jage.Generated.Types.Register();
            NetInputs.Register<Helm>();
            if (game.IsReload) return;
            // the built game's identity (empty in an unbuilt run): engine/player/tests/built_version.py compares it with the manifests
            Log.Info("hostedgame", $"identity: build {Application.BuildId}, content {Application.ContentId}, code {Application.CodeId}");
            NetWorlds.SetInstaller(Install);
            string[] args = Application.CommandLineArgs;
            ServerSettings.GameOptions.Add("--save-world");
            if (ServerSettings.FromArguments(args) is { } server)
            {
                if (SessionBootstrap.Arg(args, "--save-world") is { } folder)
                {
                    var store = KeyValueStore.Open(folder);
                    if (store == null) { Application.Quit(1); return; }
                    server.Save = store;
                    ServerSettings.Next = server;
                    var host = NetWorlds.CreateServer(server.Name);
                    if (!host.IsValid) { store.Dispose(); Application.Quit(1); return; }
                    game.Add(new SavedWorld(host, store));
                }
                else new SessionBootstrap().Initialize("hosted game");
                Log.Info("hostedgame", $"server: {server.Name} made");
                return;
            }
            if (SessionBootstrap.Arg(args, "--connect") is { } endpoint)
            {
                Me = SessionBootstrap.Arg(args, "--name") ?? "nobody";
                if (SessionBootstrap.Arg(args, "--frame-rate") is { } rate)
                {
                    Quality.VSyncCount = 0;
                    Application.TargetFrameRate = int.Parse(rate, CultureInfo.InvariantCulture);
                }
                ulong account = ulong.Parse(SessionBootstrap.Arg(args, "--account-id") ?? "0", CultureInfo.InvariantCulture);
                ulong character = ulong.Parse(SessionBootstrap.Arg(args, "--character-id") ?? "0", CultureInfo.InvariantCulture);
                var client = NetWorlds.CreateClient("client " + Me);
                string? ticket = Sessions.IssueTicket(endpoint, new NetTicket { account = account, character = character });
                bool joining = Sessions.Join(client, endpoint, ticket);
                Log.Info("hostedgame", $"client {Me}: login as account {account} character {character} to {endpoint}, join started {joining}");
                return;
            }
            Log.Warning("hostedgame", "neither --server nor --connect: nothing to do");
        }

        static void Install(GameSetup setup, NetRole role)
        {
            var w = setup.World;
            var prefab = w.Create<Transform>();
            w.Set(prefab, new Transform { position = new Vec3(100, 0, 50), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
            w.Add<NetActor>(prefab);
            w.Add<Captain>(prefab);
            w.Set(prefab, new Captain { Gold = 1000 });
            if (role == NetRole.Server || HeldHelm.After() <= 0) w.Add<Helm>(prefab);
            w.Add<NetAutoCommandTarget>(prefab);
            w.Set(prefab, new NetAutoCommandTarget { enabled = true });
            NetGhosts.RegisterPrefab(w, prefab, new NetGhostConfig { Name = "hostedgame.ship", Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.OwnerPredicted });
            if (role == NetRole.Server)
            {
                w.Set(w.Create<NetPlayerPrefab>(), new NetPlayerPrefab { prefab = prefab });
                setup.Add(new ServerCaptains());
            }
            else
            {
                setup.Add(new HeldHelm());
                setup.Add(new ClientView());
            }
        }
    }

    // A crate in the streamed world and the player's score share a commit across server processes.
    public sealed class SavedWorld : ISystem
    {
        readonly World host;
        readonly KeyValueStore store;
        readonly bool resume;
        readonly KeyValueBatch batch = new();
        readonly Func<bool> commit;
        Task<bool>? saving;
        bool placed, done;

        public SavedWorld(World server, KeyValueStore save)
        {
            host = server;
            store = save;
            resume = store.Get("player/11") == "gold 990";
            commit = () => store.Commit(batch);
        }

        public void Declare(SystemBuilder b) => b.Name("HostedGame.SavedWorld").Group(SystemGroup.Simulation);

        bool MoveCrate()
        {
            using var q = host.Query<Transform>();
            using var objects = q.CollectEntities(Allocator.Temp);
            foreach (var e in objects.AsSpan())
                if (host.Read<Transform>(e).position is { x: 96, y: 75, z: 32 })
                {
                    host.Get<Transform>(e).position = new Vec3(100, 75, 32);
                    return true;
                }
            return false;
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (done) return;
            if (saving != null)
            {
                if (!saving.IsCompleted) return;
                done = true;
                bool ok = saving.IsCompletedSuccessfully && saving.Result;
                if (ok) Log.Info("hostedgame", resume ? "restored gold 990 and moved the saved crate to 100" : "saved gold 990 and a crate at 96");
                store.Dispose();
                Application.Quit(ok ? 0 : 1);
                return;
            }
            if (!placed)
            {
                if (resume)
                {
                    if (!MoveCrate()) return;
                }
                else
                {
                    Entity crate = host.Create<Transform, ZoneChunkObject>();
                    host.Get<Transform>(crate).position = new Vec3(96, 75, 32);
                }
                placed = true;
            }
            batch.Clear();
            if (!Sessions.CaptureWorld(host, batch)) { Application.Quit(1); return; }
            if (batch.Count == 0) return;
            batch.Set("player/11", resume ? "gold 980" : "gold 990");
            saving = Task.Run(commit);
        }
    }

    // Server: says when it listens and whom it admitted, names each captain's ship and trades once for a new one; allocation-free per step.
    public sealed class ServerCaptains : ISystem
    {
        World world;
        bool listening;
        readonly HashSet<ulong> seenConnections = new();
        readonly HashSet<ulong> seenBodies = new();
        readonly Dictionary<ulong, FixedString32Bytes> pendingNames = new();
        public void Declare(SystemBuilder b) => b.Name("HostedGame.ServerCaptains").Group(SystemGroup.Simulation);
        public void OnCreate(World w) => world = w;

        public void OnUpdate(ref SystemContext ctx)
        {
            if (!listening && world.TryGetSingleton<NetListening>(out var l))
            {
                listening = true;
                Log.Info("hostedgame", $"server: listening on UDP port {l.port}");
            }
            using (var conns = world.Query<NetConnection, NetAccount>())
            using (var found = conns.CollectEntities(Allocator.Temp))
                foreach (var c in found.AsSpan())
                    if (seenConnections.Add(c.Id))
                    {
                        var a = world.Read<NetAccount>(c);
                        Log.Info("hostedgame", $"server: admitted account {a.account} character {a.character}");
                    }
            for (int i = 0; i < NetEvents.ReceivedCount(world); ++i)
                if (NetEvents.Received<Hail>(world, i, out var hail, out var from) && world.TryGet<NetAccount>(from, out var acc))
                {
                    pendingNames[acc.character] = hail.Name;
                    Log.Info("hostedgame", $"server: hail from character {acc.character}: captain {hail.Name}");
                }
            foreach (var (character, name) in pendingNames)
            {
                var body = BodyOf(character);
                if (body == Entity.Null) continue;
                world.Get<Captain>(body).Name = name;
                Log.Info("hostedgame", $"server: body player-{character} named {name}");
                pendingNames.Remove(character);
                break;
            }
            using var ships = world.Query<Captain, NetActor, Transform>();
            using var all = ships.CollectEntities(Allocator.Temp);
            foreach (var e in all.AsSpan())
            {
                ref var cap = ref world.Get<Captain>(e);
                cap.TicksAlive++;
                if (seenBodies.Add(e.Id)) LogBody(e, " new: ");
                if (cap.Trades == 0 && cap.TicksAlive == 60)
                {
                    ulong character = Character(world.Read<NetActor>(e).Id);
                    int slot = (int)(character % 4);
                    cap.Gold -= 10;
                    if (slot == 0) cap.Cargo0 += 5; else if (slot == 1) cap.Cargo1 += 5; else if (slot == 2) cap.Cargo2 += 5; else cap.Cargo3 += 5;
                    cap.Trades = 1;
                    world.Get<Transform>(e).position = new Vec3(100 + character, 0, 50 - character);
                    LogBody(e, " traded: ");
                }
            }
        }

        void LogBody(Entity e, string what)
        {
            var c = world.Read<Captain>(e);
            var t = world.Read<Transform>(e);
            Log.Info("hostedgame", $"server: body {world.Read<NetActor>(e).Id}{what}'{c.Name}' gold {c.Gold} cargo [{c.Cargo0},{c.Cargo1},{c.Cargo2},{c.Cargo3}] trades {c.Trades} at ({t.position.x:F2}, {t.position.z:F2})");
        }

#pragma warning disable JAGE0001, JAGE0018  // only while a hailed name waits for its body
        Entity BodyOf(ulong character)
        {
            string id = "player-" + character.ToString(CultureInfo.InvariantCulture);
            using var q = world.Query<Captain, NetActor>();
            using var all = q.CollectEntities(Allocator.Temp);
            foreach (var e in all.AsSpan()) if (world.Read<NetActor>(e).Id == id) return e;
            return Entity.Null;
        }
#pragma warning restore JAGE0001, JAGE0018

        static ulong Character(string id) => id.StartsWith("player-", StringComparison.Ordinal) && ulong.TryParse(id.AsSpan(7), NumberStyles.Integer, CultureInfo.InvariantCulture, out ulong c) ? c : 0;
    }

    // Client: holds the helm of its own ship every tick (turn 0.3, full throttle), a command each tick the run's clock answers to.
    public sealed class HeldHelm : ISystem
    {
        World world;
        readonly long after = After();
        long joinedTicks;
        bool taking;
        public static long After() => long.Parse(SessionBootstrap.Arg(Application.CommandLineArgs, "--helm-after") ?? "0", CultureInfo.InvariantCulture);
        public void Declare(SystemBuilder b) => b.Name("HostedGame.HeldHelm").Group(SystemGroup.Input);
        public void OnCreate(World w) => world = w;

        public void OnUpdate(ref SystemContext ctx)
        {
            if (after > 0 && !taking)
            {
                if (joinedTicks > 0 || Sessions.IsJoined(world)) ++joinedTicks;
                if (joinedTicks <= after) return;
                using var ships = world.Query<Captain, NetOwnedLocally>();
                using var owned = ships.CollectEntities(Allocator.Temp);
                foreach (var e in owned.AsSpan()) world.Add<Helm>(e);
                taking = owned.Length > 0;
                if (taking) Log.Info("hostedgame", $"client {HostedGameApp.Me}: the helm takes inputs {after} ticks after joining");
            }
            using var mine = world.Query<Helm, NetOwnedLocally>();
            using var all = mine.CollectEntities(Allocator.Temp);
            foreach (var e in all.AsSpan()) world.Get<Helm>(e) = new Helm { Turn = 0.3f, Throttle = 1 };
        }
    }

    // Client: in game, sends its name once, logs every change of the ships it holds and every step back of its interpolation tick, and quits once every expected captain has traded.
    public sealed class ClientView : ISystem
    {
        World world;
        bool inGame, hailed, quitting;
        ulong lastView;
        uint lastInterpolation;
        int interpolationBack;
        FixedString32Bytes[] expected = Array.Empty<FixedString32Bytes>();
        bool[] traded = Array.Empty<bool>();
        readonly double limit = double.Parse(SessionBootstrap.Arg(Application.CommandLineArgs, "--seconds") ?? "120", CultureInfo.InvariantCulture);
        readonly System.Diagnostics.Stopwatch clock = System.Diagnostics.Stopwatch.StartNew();
        public void Declare(SystemBuilder b) => b.Name("HostedGame.ClientView").Group(SystemGroup.Simulation);

        public void OnCreate(World w)
        {
            world = w;
            string[] names = (SessionBootstrap.Arg(Application.CommandLineArgs, "--expect") ?? "").Split(',', StringSplitOptions.RemoveEmptyEntries);
            expected = new FixedString32Bytes[names.Length];
            for (int i = 0; i < names.Length; ++i) expected[i] = names[i];
            traded = new bool[names.Length];
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (quitting) return;
            bool joined = Sessions.IsJoined(world);
            if (joined != inGame)
            {
                inGame = joined;
                Log.Info("hostedgame", $"client {HostedGameApp.Me}: {(joined ? "in game" : "not in game")}");
            }
            if (joined && !hailed) hailed = NetEvents.Send(world, new Hail { Name = HostedGameApp.Me });
            if (world.TryGetSingleton<NetTime>(out var time) && time.interpolation_tick.value != 0)
            {
                uint tick = time.interpolation_tick.value;
                if (lastInterpolation != 0 && (int)(tick - lastInterpolation) < 0 && interpolationBack++ == 0)
                    Log.Warning("hostedgame", $"client {HostedGameApp.Me}: the interpolation tick went back from {lastInterpolation} to {tick}");
                lastInterpolation = tick;
            }
            using var ships = world.Query<Captain, NetActor, Transform>();
            using var all = ships.CollectEntities(Allocator.Temp);
            ulong view = 1469598103934665603UL ^ (ulong)all.Length;
            foreach (var e in all.AsSpan())
            {
                var cap = world.Read<Captain>(e);
                var t = world.Read<Transform>(e);
                for (int i = 0; i < expected.Length; ++i) if (cap.Trades > 0 && cap.Name.Equals(expected[i])) traded[i] = true;
                view = (view ^ (ulong)(uint)HashCode.Combine(cap.Name.GetHashCode(), cap.Gold, cap.Cargo0, cap.Cargo1, cap.Cargo2, cap.Cargo3, cap.Trades)) * 1099511628211UL;
                view = (view ^ (ulong)BitConverter.SingleToUInt32Bits(t.position.x) ^ ((ulong)BitConverter.SingleToUInt32Bits(t.position.z) << 32)) * 1099511628211UL;
            }
            if (view != lastView)
            {
                lastView = view;
                LogView(all.AsSpan());
            }
            if (expected.Length == 0 && clock.Elapsed.TotalSeconds > limit)
            {
                quitting = true;
                Log.Info("hostedgame", $"client {HostedGameApp.Me}: no captain to expect, leaving after {limit} s");
                Application.Quit(0);
                return;
            }
            bool everyone = expected.Length > 0;
            foreach (bool done in traded) everyone &= done;
            if (everyone || clock.Elapsed.TotalSeconds > limit)
                Log.Info("hostedgame", $"client {HostedGameApp.Me}: the interpolation tick went back {interpolationBack} times");
            if (everyone)
            {
                quitting = true;
                Log.Info("hostedgame", $"client {HostedGameApp.Me}: every expected captain traded, leaving");
                Application.Quit(0);
            }
            else if (clock.Elapsed.TotalSeconds > limit)
            {
                quitting = true;
                Log.Error("hostedgame", $"client {HostedGameApp.Me}: not every expected captain traded within {limit} s");
                Application.Quit(1);
            }
        }

        void LogView(ReadOnlySpan<Entity> ships)
        {
            Log.Info("hostedgame", $"client {HostedGameApp.Me} sees {ships.Length} ships");
            foreach (var e in ships)
            {
                var c = world.Read<Captain>(e);
                var t = world.Read<Transform>(e);
                string mine = world.Has<NetOwnedLocally>(e) ? " (mine)" : "";
                Log.Info("hostedgame", $"client {HostedGameApp.Me} sees ship {world.Read<NetActor>(e).Id}{mine}: '{c.Name}' gold {c.Gold} cargo [{c.Cargo0},{c.Cargo1},{c.Cargo2},{c.Cargo3}] trades {c.Trades} at ({t.position.x:F2}, {t.position.z:F2})");
            }
        }
    }
}
