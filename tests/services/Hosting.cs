// Hosted servers from C# (manual 29, "Hosted server settings"): the command line, a provider's own settings, slots, addresses, budgets and saves.
using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using Jage;
using Jage.Collections;
using Jage.Components;

namespace ServicesFixture
{
    internal sealed class TideOptions : ServerOptions
    {
        private sealed class TideSettings : ServerSettings { public TideSettings() { Provider = "tides"; } }
        public override IReadOnlyCollection<string> Names { get; } = new[] { "--moon" };
        public override ServerSettings? Read(string[] args) => SessionBootstrap.Flag(args, "--moon") ? new TideSettings() : null;
    }

    /// <summary>The settings of the provider `sea`, which the test program registers.</summary>
    internal sealed class SeaSettings : ServerSettings
    {
        public double Tide;
        public SeaSettings() { Provider = "sea"; }
        protected override void Write(System.Text.Json.Utf8JsonWriter w) { if (Tide != 0) WriteNumber(w, "tide", Tide); }

        internal sealed class CommandLine : ServerOptions
        {
            public override IReadOnlyCollection<string> Names { get; } = new[] { "--sea", "--tide" };
            public override ServerSettings? Read(string[] args)
            {
                if (!SessionBootstrap.Flag(args, "--sea") && !SessionBootstrap.Flag(args, "--tide")) return null;
                var s = new SeaSettings { Name = SessionBootstrap.Arg(args, "--sea") ?? "" };
                s.Number(args, "--tide", ref s.Tide, zero: false);
                return s;
            }
        }
    }

    public static unsafe partial class Calls
    {
        private sealed class ManagedProtection : IAntiCheatProvider
        {
            public string Name => "managed";
            public string Version => "1";
            public bool Client => true;
            public bool Server => true;
            public string ServerName = "";
            public int Joined, Left, Ends;
            private AntiCheatHost _host = null!, _client = null!;
            public bool BeginServer(AntiCheatHost host, string name)
            {
                _host = host;
                ServerName = name;
                return true;
            }
            public bool BeginClient(AntiCheatHost host, string subject)
            {
                _client = host;
                host.LocalState(Integrity.Protected, 1, "verified");
                return true;
            }
            public void EndClient()
            {
                ++Ends;
                _client.LocalState(Integrity.Violated, 2, "stale");
            }
            public void EndServer() => ++Ends;
            public void RegisterPeer(PeerIdentity peer)
            {
                ++Joined;
                _host.PeerState(peer.Connection, Integrity.Protected);
            }
            public void UnregisterPeer(uint connection) => ++Left;
            public void Receive(uint connection, ReadOnlySpan<byte> message) { }
            public void Tick(uint tick) { }
            public void Forward(System.Text.Json.JsonElement violation) { }
            public void Sanction(uint connection, PeerAction action, uint seconds, string reason) { }
        }

        [UnmanagedCallersOnly]
        public static int AuthorityCheck(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var provider = new ManagedProtection();
            r.Put("register", AntiCheat.Register(provider));
            var server = NetWorlds.CreateServer("rules");
            r.Put("policy", Authority.SetPolicy(server, "{\"providers\":{\"require\":[\"managed\"]}}"));
            var client = NetWorlds.CreateClient("guest");
            r.Put("client", Authority.Declare(client, "game.loot", CheckKind.Game));
            r.Put("declare", Authority.Declare(server, "game.loot", CheckKind.Game));
            int seen = 0;
            r.Put("check", Authority.Check<ClientRelease>(server, "game.loot", (in CheckContext ctx, in ClientRelease e) =>
            {
                ++seen;
                if (seen == 2) throw new InvalidOperationException("check failure");
                return seen == 1 ? ctx.Fail(4, 3) : CheckResult.Pass;
            }));
            NetWorlds.Listen(server, "loopback");
            NetWorlds.Connect(client, "loopback");
            long now = 0;
            for (int i = 0; i < 30; ++i) NetWorlds.Update(now += 34000000);
            r.Put("sent", NetEvents.Send(client, new ClientRelease()));
            for (int i = 0; i < 30 && seen == 0; ++i) NetWorlds.Update(now += 34000000);
            r.Put("seen", seen);
            r.Put("record", Authority.Violations(server).Contains("game.loot"));
            r.Put("providers", AntiCheat.Providers(server).Contains("null"));
            r.Put("protected", AntiCheat.Local.State == Integrity.Protected && provider.Joined == 1);
            r.Put("name", provider.ServerName);
            var other = NetWorlds.CreateClient("second");
            NetWorlds.Connect(other, "loopback");
            for (int i = 0; i < 30; ++i) NetWorlds.Update(now += 34000000);
            bool scored = false, delivered = false;
            foreach (var sender in new[] { client, other })
            {
                if (!NetEvents.Send(sender, new ClientRelease())) scored = true;
                for (int i = 0; i < 10; ++i)
                {
                    NetWorlds.Update(now += 34000000);
                    scored |= Authority.Violations(server).Contains("game.loot");
                    for (int j = 0; j < NetEvents.ReceivedCount(server); ++j)
                        if (NetEvents.Received<ClientRelease>(server, j, out _, out _)) delivered = seen == 3;
                }
            }
            r.Put("isolated", !scored && delivered && seen == 3);
            NetWorlds.Destroy(other);
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
            r.Put("closed", provider.Left == 2 && provider.Ends == 3 && AntiCheat.Local.State == Integrity.Unknown);
        });

        // services.reload_ui and units_ui: the test game's probe documents alive, its probe maps registered, the gamepad-letters glyph set and each game's Changed count
        [UnmanagedCallersOnly]
        public static int UiProbesAlive(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var documents = new List<string>();
            foreach (var d in Jage.UI.Document.All) if (d.Root.Name.StartsWith("probe-", StringComparison.Ordinal)) documents.Add(d.Root.Name);
            documents.Sort(StringComparer.Ordinal);
            var maps = new List<string>();
            for (int n = 1; n <= 4; ++n) if (Jage.Input.InputActionMap.Find("probe-map-" + n) != null) maps.Add("probe-map-" + n);
            r.Put("documents", string.Join(",", documents));
            r.Put("maps", string.Join(",", maps));
            r.Put("glyphs", Jage.Input.InputGlyphSets.Current(Jage.Input.InputDeviceClass.GamepadLetters).Name);
            r.Put("changed", System.AppContext.GetData("jage.testgame.glyph-changed-1") + "," + System.AppContext.GetData("jage.testgame.glyph-changed-2"));
            r.Put("changes", System.AppContext.GetData("jage.testgame.glyph-changes-1") + "," + System.AppContext.GetData("jage.testgame.glyph-changes-2") + "," + System.AppContext.GetData("jage.testgame.glyph-changes-3"));
        });

        // services.units_ui: a binding added to probe-map-1 from outside any game's code, so its BindingsChanged runs as the map's unit
        [UnmanagedCallersOnly]
        public static int BindProbeMap(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var map = Jage.Input.InputActionMap.Find("probe-map-1");
            r.Put("bound", map != null && map.TryGet("jump", out var jump) && jump!.AddBinding("<Keyboard>/g") >= 0);
        });

        [UnmanagedCallersOnly]
        public static int HostedSlots(byte* utf8, int length) => Call(utf8, length, r =>
        {
            static ServerSettings Settings(string n) => ServerSettings.FromArguments(new[] { "--server", "fleet", "--port", "0", "--max-clients", n })!;
            var pier = NetWorlds.CreateServer("fleet");
            ushort port = Jage.Sessions.Host(pier, Settings("96"));
            string endpoint = "udp://127.0.0.1:" + port;
            var clients = new List<World>();
            long now = 0;
            void Step() => NetWorlds.Update(now += 33_333_334);
            World Connect(int i)
            {
                var client = NetWorlds.CreateThinClient("crew" + i);
                clients.Add(client);
                string? ticket = Jage.Sessions.IssueTicket(endpoint, new NetTicket { account = (ulong)i, character = (ulong)i });
                if (ticket != null) Jage.Sessions.Join(client, endpoint, ticket);
                return client;
            }
            for (int i = 1; i <= 96; ++i)
            {
                Connect(i);
                // All tickets arrive from one IP, limited to four connects per second.
                for (int j = 0; j < 10; ++j) Step();
                if (i == 80 || i == 96)
                {
                    using var accounts = pier.Query<NetAccount, NetApproved>();
                    r.Put("admitted" + i, accounts.EntityCount);
                }
            }
            World last = Connect(97);
            for (int j = 0; j < 30; ++j) Step();
            r.Put("last", last.GetSingleton<NetConnection>().reason.ToString());
            foreach (var client in clients) NetWorlds.Destroy(client);
            NetWorlds.Destroy(pier);
            foreach (string value in new[] { "65536", "-1", "99999999999" })
            {
                pier = NetWorlds.CreateServer("invalid fleet");
                bool bound = false;
                void Hear(int severity, string subsystem, string line) => bound |= line.Contains("MaxClients") && line.Contains("65535");
                Application.LogReceived += Hear;
                r.Put(value, Jage.Sessions.Host(pier, Settings(value)) == 0 && bound && !pier.TryGetSingletonEntity<NetServerInfo>(out _));
                Application.LogReceived -= Hear;
                NetWorlds.Destroy(pier);
            }
        });

        // a ticketed join behind the network simulator and a switch that names another line, against two hosted servers over UDP
        [UnmanagedCallersOnly]
        public static int SimulatedTicket(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var west = NetWorlds.CreateServer("line west");
            var east = NetWorlds.CreateServer("line east");
            var client = NetWorlds.CreateThinClient("line client");
            string Hosted(World server, string name) => "udp://127.0.0.1:" + Jage.Sessions.Host(server, ServerSettings.FromArguments(new[] { "--server", name, "--port", "0" })!);
            string to = Hosted(west, "west"), next = Hosted(east, "east");
            string? first = Jage.Sessions.IssueTicket(to, new NetTicket { account = 5, character = 5 });
            string? second = Jage.Sessions.IssueTicket(next, new NetTicket { account = 5, character = 5 });
            long now = 0;
            bool InGame()
            {
                var clock = System.Diagnostics.Stopwatch.StartNew();
                // a switch keeps the client in game while its new connection comes up
                bool Plays() => Jage.Sessions.IsJoined(client) && client.GetSingleton<NetConnection>().state == NetLinkState.Connected;
                while (!Plays() && clock.Elapsed.TotalSeconds < 60) { NetWorlds.Update(now += 33_333_334); System.Threading.Thread.Sleep(1); }
                return Plays();
            }
            var up = new SimProfile { LatencyMs = 80, Loss = 0.03 };
            var down = new SimProfile { LatencyMs = 60 };
            r.Put("join", first != null && Jage.Sessions.Join(client, to, first, up, down, 9) && InGame());
            r.Put("counts", NetWorlds.SimulatedLinkStatistics(client, out var sent, out var got) && sent.Sent > 0 && got.Delivered > 0);
            r.Put("changed", NetWorlds.SetSimulatedLink(client, down));
            r.Put("switch", second != null && NetWorlds.SwitchServer(client, Convert.FromBase64String(second), up, down, 10));
            r.Put("line", NetWorlds.SimulatedLinkStatistics(client, out _, out _));
            r.Put("refused", second != null && !NetWorlds.SwitchServer(client, Convert.FromBase64String(second), new SimProfile { Loss = 2 }, down, 10));
            // by the endpoint a handover names: one that is no web endpoint goes by the token, one nobody can read and a token of another length go nowhere
            string? third = Jage.Sessions.IssueTicket(to, new NetTicket { account = 5, character = 5 });
            byte[] back = Convert.FromBase64String(third ?? "");
            r.Put("unread", !NetWorlds.SwitchServer(client, "https://", back) && !NetWorlds.SwitchServer(client, "wss://play.example/jage", new byte[1023]) && InGame());
            r.Put("endpoint", NetWorlds.SwitchServer(client, to, back, 0) && InGame());
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(west);
            NetWorlds.Destroy(east);
        });

        [UnmanagedCallersOnly]
        public static int OpenServer(byte* utf8, int length) => Call(utf8, length, r =>
        {
            string dir = Path.GetDirectoryName(r.Out)!, folder = Path.Combine(dir, "save");
            long now = 1_000_000_000L;
            bool Wait(Func<bool> done)
            {
                var clock = System.Diagnostics.Stopwatch.StartNew();
                while (!done())
                {
                    if (clock.Elapsed.TotalSeconds > 60) return false;
                    NetWorlds.Update(now += 1_000_000_000L / 30);
                    System.Threading.Thread.Sleep(1);
                }
                return true;
            }
            string log = "";
            void Hear(int severity, string subsystem, string line) { if (subsystem == "persist") log += line + "|"; }
            string Refused(ServerSettings settings)
            {
                var world = NetWorlds.CreateServer("refused");
                log = "";
                Application.LogReceived += Hear;
                ushort port = Jage.Sessions.Host(world, settings);
                Application.LogReceived -= Hear;
                NetWorlds.Destroy(world);
                return port + " " + log;
            }
            r.Put("unknown", Refused(new ServerSettings { Name = "coop", Provider = "nowhere" }));
            // the command line: a provider's options choose the provider, --server alone the open server, and an option nobody knows refuses the host
            var ofSea = new SeaSettings.CommandLine();
            ServerSettings.Parsers.Add(ofSea);
            var sea = ServerSettings.FromArguments(new[] { "jage", "serve", "--frames", "3", "--", "--server", "pier", "--tide", "4", "--linger", "9" }) as SeaSettings;
            r.Put("parsed", sea != null && sea.Name == "pier" && sea.Provider == "sea" && sea.Tide == 4 && sea.Linger == 9 && sea.UnknownOptions.Count == 0);
            var plain = ServerSettings.FromArguments(new[] { "--server", "pier", "--world", "w" })!;
            r.Put("plain", plain.GetType() == typeof(ServerSettings) && plain.Provider == null && plain.World == "w" && ServerSettings.FromArguments(new[] { "--data", "store" }) == null);
            string[] line = { "--server", "pier", "--port", "0", "--wind", "4", "--dta", "store" };
            ServerSettings.GameOptions.Add("--wind");
            var mistyped = ServerSettings.FromArguments(line)!;
            string netLog = "";
            void HearNet(int severity, string subsystem, string text) { if (subsystem == "net") netLog += text; }
            Application.LogReceived += HearNet;
            r.Put("mistyped", Refused(mistyped).StartsWith("0 ", StringComparison.Ordinal) && netLog.Contains("nobody knows --dta (", StringComparison.Ordinal));
            Application.LogReceived -= HearNet;
            ServerSettings.GameOptions.Remove("--wind");
            // an option written with its value: the refusal names the option and keeps the value back
            r.Put("secret", string.Join(",", ServerSettings.FromArguments(new[] { "--server", "pier", "--password=abc" })!.UnknownOptions));
            var tides = new TideOptions();
            ServerSettings.Parsers.Add(tides);
            r.Put("one_parser", ServerSettings.FromArguments(new[] { "--server", "pier", "--moon", "full" }) is { Provider: "tides", Name: "pier", UnknownOptions.Count: 0 });
            r.Put("two_parsers", string.Join(",", ServerSettings.FromArguments(new[] { "--server", "pier", "--moon", "full", "--tide", "4" })!.UnknownOptions));
            ServerSettings.Parsers.Remove(tides);
            // two games of one process that reference one module: each registers it, and the newest reads the line
            var copy = new SeaSettings.CommandLine();
            ServerSettings.Parsers.Add(copy);
            r.Put("twice", ServerSettings.FromArguments(new[] { "--server", "pier", "--tide", "4" }) is SeaSettings { UnknownOptions.Count: 0 });
            ServerSettings.Parsers.Remove(copy);
            var tuned = (SeaSettings)ServerSettings.FromArguments(new[] { "--sea", "west", "--no-release-gate", "--release-wait", "5", "--content-retry", "0.5", "--tide", "2.5" })!;
            r.Put("tuned", tuned is { ReleaseGate: false, ReleaseWait: 5, ContentRetry: 0.5, Tide: 2.5, UnknownOptions.Count: 0 });
            // a value nobody can read, a 0 that would mean the default and one out of the server's range: each refuses the host with its reason in the log
            string Line(params string[] words)
            {
                netLog = "";
                Application.LogReceived += HearNet;
                string answer = Refused(ServerSettings.FromArguments(words)!);
                Application.LogReceived -= HearNet;
                return answer.Split(' ')[0] + " " + netLog + ";";
            }
            r.Put("refused_open", Line("--server", "pier", "--port", "0", "--release-wait", "nan") + Line("--server", "pier", "--port", "0", "--release-wait", "9999") + Line("--server", "pier", "--port", "99999")
                + Line("--server", "pier", "--spawn", "1,x,3") + Line("--server", "pier", "--project", "--public", "1.2.3.4:1") + Line("jage", "--", "--server"));
            r.Put("refused_sea", Line("--sea", "west", "--port", "0", "--tide", "-1") + Line("--sea", "west", "--port", "0", "--tide", "0") + Line("--sea", "west", "--port", "0", "--release-wait", "9999")
                + Line("--sea", "west", "--port", "0", "--content-retry"));
            r.Put("refused_code", Refused(new SeaSettings { Name = "west", Port = 0, Tide = double.NaN }).Split(' ')[0]);
            ServerSettings.Parsers.Remove(ofSea);
            // a range the engine refuses is refused before the world is hosted, so a game that hosts it itself keeps no open port
            var unopened = NetWorlds.CreateServer("unopened");
            bool opened = Jage.Sessions.Host(unopened, new ServerSettings { Name = "unopened", Port = 0, ReleaseWait = 9999 }) != 0 || unopened.TryGetSingletonEntity<NetServerInfo>(out _);
            bool hosted = Jage.Sessions.Host(unopened, new ServerSettings { Name = "unopened", Port = 0 }) != 0 && unopened.TryGetSingletonEntity<NetServerInfo>(out _);
            NetWorlds.Destroy(unopened);
            r.Put("before_listening", !opened && hosted);
            r.Put("mute", ModuleServices.Request(null, "mute", "{}"));
            r.Put("service", ModuleServices.Request(null, "tides", "{}").ReplaceLineEndings(" "));
            var bare = NetWorlds.CreateServer("no server");
            NetWorlds.Destroy(bare);
            string dead;
            try { dead = ModuleServices.Request(bare, "mute", "{}"); }
            catch (Exception e) { dead = e.GetType().Name; }
            r.Put("dead_world", dead);
            var source = Jage.Sessions.TicketSource;
            string asked = "";
            Jage.Sessions.TicketSource = (string endpoint, out string? ticket, out string? why) => { asked = endpoint; ticket = null; why = "the tide office is closed"; return false; };
            netLog = "";
            Application.LogReceived += HearNet;
            var waiting = NetWorlds.CreateThinClient("no ticket");
            r.Put("source", !Jage.Sessions.Join(waiting, "udp://127.0.0.1:9") && asked == "udp://127.0.0.1:9" && netLog.Contains("join: the tide office is closed", StringComparison.Ordinal));
            Application.LogReceived -= HearNet;
            NetWorlds.Destroy(waiting);
            Jage.Sessions.TicketSource = source;
            r.Put("foreign", Refused(new SeaSettings { Name = "coop", Provider = null, Tide = 3 }));

            ServerSettings Settings(KeyValueStore save) => new() { Name = "coop", Project = Path.Combine(dir, "project"), World = "world", Spawn = new Vec3(224, 0, 224), Save = save };
            KeyValueStore store = KeyValueStore.Open(folder)!, other = KeyValueStore.Open(Path.Combine(dir, "other"))!;
            var server = NetWorlds.CreateServer("coop");
            r.Put("host", Jage.Sessions.Host(server, Settings(store)) != 0);
            int Crates(World w)
            {
                using var q = w.Query<Transform>();
                using var all = q.CollectEntities(Allocator.Temp);
                int n = 0;
                foreach (Entity e in all.AsSpan()) if (w.Read<Transform>(e).position is { x: 224 or 230, y: 5, z: 224 }) ++n;
                return n;
            }
            Entity Placed(float x)
            {
                Entity e = server.Create<Transform, ZoneChunkObject>();
                server.Get<Transform>(e).position = new Vec3(x, 5, 224);
                return e;
            }
            Placed(224);
            Entity sunk = Placed(230);
            var world = new KeyValueBatch();
            r.Put("capture", Wait(() =>
            {
                world.Clear();
                return Jage.Sessions.CaptureWorld(server, world) && world.Count == 2;
            }));
            world.Set("player/9", "gold 5");
            r.Put("elsewhere", other.Commit(world) && other.Keys("chunkstate/world/").Length == 2);
            var next = new KeyValueBatch();
            r.Put("again", Jage.Sessions.CaptureWorld(server, next) && next.Count == 2);
            r.Put("commit", store.Commit(next) && store.Keys("chunkstate/world/").Length == 2);
            r.Put("older", store.Commit(world));
            // the batch that holds a crate's erase is dropped: the next one holds it again
            server.Destroy(sunk);
            for (int i = 0; i < 2; ++i)
            {
                next.Clear();
                r.Put("erase" + i, Jage.Sessions.CaptureWorld(server, next) && next.Count == 2);
            }
            r.Put("stored", store.Commit(next) && store.Keys("chunkstate/world/").Length == 1);
            // one batch for several saves without Clear holds the world's newest capture alone
            var kept = new KeyValueBatch().Set("player/9", "gold 6");
            bool reused = true;
            for (int i = 0; i < 3; ++i) reused &= Jage.Sessions.CaptureWorld(server, kept) && kept.Count == 2 && store.Commit(kept);
            r.Put("reused", reused && store.Get("player/9") == "gold 6");
            // saves on worker threads while the server steps and captures the next ones
            var saves = new List<System.Threading.Tasks.Task>();
            bool captured = true;
            Entity comes = default;
            for (int i = 0; i < 60; ++i)
            {
                if (i > 0) server.Destroy(comes);
                comes = Placed(224);
                server.Get<Transform>(comes).position = new Vec3(224, 9, 224);
                NetWorlds.Update(now += 1_000_000_000L / 30);
                var save = new KeyValueBatch();
                captured &= Jage.Sessions.CaptureWorld(server, save);
                saves.Add(System.Threading.Tasks.Task.Run(() => store.Commit(save)));
            }
            System.Threading.Tasks.Task.WaitAll(saves.ToArray());
            server.Destroy(comes);
            KeyValueBatch stale = new(), last = new();
            r.Put("worker", captured && Jage.Sessions.CaptureWorld(server, stale) && Jage.Sessions.CaptureWorld(server, last) && store.Commit(last) && store.Keys("chunkstate/world/").Length == 1);
            r.Put("calls", Jage.Sessions.HoldAdmission(server, default, default) + " " + Jage.Sessions.DrainReady(server) + " " + Jage.Sessions.Patch(server));
            NetWorlds.Destroy(server);
            r.Put("late", System.Threading.Tasks.Task.Run(() => store.Commit(stale)).Result);
            store.Dispose();

            store = KeyValueStore.Open(folder)!;
            server = NetWorlds.CreateServer("coop");
            Jage.Sessions.Host(server, Settings(store));
            r.Put("back", Wait(() => Crates(server) != 0) && Crates(server) == 1);
            store.Dispose();
            NetWorlds.Destroy(server);
            other.Dispose();
        });

        [UnmanagedCallersOnly]
        public static int HostedBudget(byte* utf8, int length) => Call(utf8, length, r =>
        {
            foreach (int rate in new[] { 128, 96, 0 })
            {
                var server = NetWorlds.CreateServer("budget");
                var client = NetWorlds.CreateClient("voyager");
                foreach (var w in new[] { server, client })
                    NetGhosts.RegisterPrefab(w, w.Create<Transform>(), new NetGhostConfig { Name = "budget.box", Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.Interpolated });
                var settings = ServerSettings.FromArguments(new[] { "--server", "budget", "--port", "0", "--bandwidth-kbps", rate.ToString() })!;
                ushort port = Jage.Sessions.Host(server, settings);
                server.TryGetSingletonEntity<NetSendSettings>(out var send);
                server.Get<NetSendSettings>(send).snapshot_bytes = 320;
                var ghosts = new Entity[112];
                for (int i = 0; i < ghosts.Length; ++i) ghosts[i] = NetGhosts.Spawn(server, "budget.box");
                Jage.Sessions.Join(client, "udp://127.0.0.1:" + port);
                long now = 0;
                void Step()
                {
                    for (int i = 0; i < ghosts.Length; ++i)
                        server.Set(ghosts[i], new Transform { position = new Vec3((float)(now % 23), (float)(now % 47), (float)(now % 29)), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
                    NetWorlds.Update(now += 33_333_334);
                }
                for (int i = 0; i < 75; ++i) Step();
                server.TryGetSingletonEntity<NetConnection>(out var peer);
                var sent = new ulong[121];
                bool queued = true;
                ulong peak = 0;
                var start = NetWorlds.Statistics(server);
                var received = NetWorlds.Statistics(client);
                for (int tick = 0; tick <= 120; ++tick)
                {
                    NetWorlds.ConnectionStatistics(server, peer, out var link);
                    sent[tick] = link.BytesSent;
                    if (tick >= 30) peak = Math.Max(peak, sent[tick] - sent[tick - 30]);
                    if (tick == 120) break;
                    if (tick % 30 == 0)
                        for (int k = 0; k < 160; ++k)
                            queued &= NetEvents.Send(server, default(CsgNetOperation) with { ghost = -1, sequence = (uint)(tick * 160 + k) }, peer);
                    Step();
                }
                var end = NetWorlds.Statistics(server);
                var got = NetWorlds.Statistics(client);
                r.Put("peak" + rate, peak);
                r.Put("ticks" + rate, got.Snapshots - received.Snapshots);
                r.Put("payload" + rate, (end.SnapshotBytes - start.SnapshotBytes) / 120);
                r.Put("events" + rate, queued && got.EventsReceived > received.EventsReceived);
                NetWorlds.Destroy(client);
                NetWorlds.Destroy(server);
            }
        });

        [UnmanagedCallersOnly]
        public static int WebSession(byte* utf8, int length) => Call(utf8, length, r =>
        {
            string websocket = "", webtransport = "", log = "";
            void Hear(int severity, string subsystem, string line)
            {
                log += line + "\n";
                int at = line.IndexOf("listens for pages on ", StringComparison.Ordinal);
                if (at < 0) return;
                string endpoint = line.Substring(at + "listens for pages on ".Length);
                if (endpoint.StartsWith("ws:", StringComparison.Ordinal)) websocket = endpoint;
                else webtransport = endpoint;
            }
            Application.LogReceived += Hear;
            var clock = System.Diagnostics.Stopwatch.StartNew();
            var server = NetWorlds.CreateServer("harbour");
            var settings = ServerSettings.FromArguments(new[] { "--server", "harbour", "--port", "0", "--websocket", "0", "--webtransport", "0", "--web-host", "localhost", "--web-origin", "*" })!;
            string udp = "udp://127.0.0.1:" + Jage.Sessions.Host(server, settings);
            r.Put("listens", websocket.StartsWith("ws://localhost:", StringComparison.Ordinal) && webtransport.StartsWith("https://localhost:", StringComparison.Ordinal) && webtransport.Contains("#sha-256="));
            ulong account = 0;
            var machines = new HashSet<string>();
            foreach (string endpoint in new[] { udp, websocket, webtransport })
            {
                var client = NetWorlds.CreateThinClient("page" + ++account);
                string? ticket = Jage.Sessions.IssueTicket(udp, new NetTicket { account = account, character = account });
                bool joined = ticket != null && Jage.Sessions.Join(client, endpoint, ticket);
                for (long end = clock.ElapsedMilliseconds + 60_000; joined && !Jage.Sessions.IsJoined(client) && clock.ElapsedMilliseconds < end; System.Threading.Thread.Sleep(1)) NetWorlds.Update(clock.Elapsed.Ticks * 100 + 1);
                r.Put("join" + account, joined && Jage.Sessions.IsJoined(client));
                using var links = server.Query<NetConnection>();
                using var peers = links.CollectEntities(Jage.Collections.Allocator.Temp);
                bool machine = false;
                for (int i = 0; i < peers.Length; ++i)
                {
                    string address = server.GetSingleton<NetDriver>().GetRemoteEndPoint(server.Read<NetConnection>(peers[i])).Address;
                    machine |= address.StartsWith("127.0.0.1:", StringComparison.Ordinal) && machines.Add(address);
                }
                r.Put("remote" + account, machine);
                NetWorlds.Destroy(client);
            }
            var guest = NetWorlds.CreateThinClient("guest");
            r.Put("ticketless", !NetWorlds.Connect(guest, websocket) && log.Contains("takes a connect token"));
            NetWorlds.Destroy(guest);
            NetWorlds.Destroy(server);
            r.Put("number", ServerSettings.FromArguments(new[] { "--server", "harbour", "--websocket", "many" })!.UnknownOptions.Count == 1);
            var open = NetWorlds.CreateServer("open");
            r.Put("unnamed", Jage.Sessions.Host(open, ServerSettings.FromArguments(new[] { "--server", "open", "--port", "0", "--websocket", "0" })!) == 0 && log.Contains("names the hosts it is addressed by"));
            r.Put("proxy", Jage.Sessions.Host(open, ServerSettings.FromArguments(new[] { "--server", "open", "--port", "0", "--websocket", "0", "--websocket-bind", "127.0.0.1", "--web-host", "*", "--web-origin", "*", "--web-proxy", "proxy.example" })!) == 0 && log.Contains("\"proxy.example\" is no proxy"));
            NetWorlds.Destroy(open);
            Application.LogReceived -= Hear;
        });

        [UnmanagedCallersOnly]
        public static int HostedAddresses(byte* utf8, int length) => Call(utf8, length, r =>
        {
            int notices = 0;
            void Hear(int severity, string subsystem, string line)
            {
                if (severity == 1 && line.Contains("address check is off")) ++notices;
            }
            Application.LogReceived += Hear;
            long now = 0;
            ushort Run(string name, string[] flags, ushort port = 0)
            {
                var args = new List<string> { "--server", name, "--port", port.ToString() };
                args.AddRange(flags);
                var pier = NetWorlds.CreateServer(name);
                ushort bound = Jage.Sessions.Host(pier, ServerSettings.FromArguments(args.ToArray())!);
                var client = NetWorlds.CreateThinClient("visitor");
                string endpoint = "udp://127.0.0.1:" + bound;
                string? ticket = Jage.Sessions.IssueTicket(endpoint, new NetTicket { account = 1, character = 1 });
                bool joined = ticket != null && Jage.Sessions.Join(client, endpoint, ticket);
                long peak = 0;
                for (int i = 0; i < 360; ++i)
                {
                    NetWorlds.Update(now += 33_333_334);
                    using var peers = pier.Query<NetConnection>();
                    peak = Math.Max(peak, peers.EntityCount);
                }
                r.Put(name, joined && peak == 1);
                if (name == "pierB")
                {
                    r.Put("reason", client.GetSingleton<NetConnection>().reason.ToString());
                    r.Put("empty", peak == 0);
                }
                NetWorlds.Destroy(client);
                NetWorlds.Destroy(pier);
                return bound;
            }
            ushort a = Run("pierA", Array.Empty<string>());
            r.Put("off", notices);
            // Deliver the same public endpoint to a replacement listener whose public address differs.
            Run("pierB", new[] { "--public", "192.0.2.1:7911" }, a);
            Run("alias", new[] { "--public", "[2001:db8::1]:7911", "--public", "127.0.0.1:" + a }, a);
            r.Put("total", notices);
            Application.LogReceived -= Hear;
            foreach (string invalid in new[] { "localhost:7911", "0.0.0.0:7911", "127.0.0.1:0", "local:7", "" })
            {
                var pier = NetWorlds.CreateServer("invalid public");
                var settings = ServerSettings.FromArguments(new[] { "--server", "bad", "--port", "0", "--public", invalid })!;
                r.Put("bad" + invalid, Jage.Sessions.Host(pier, settings) == 0);
                NetWorlds.Destroy(pier);
            }
        });

        [UnmanagedCallersOnly]
        public static int HostedReceiveLimits(byte* utf8, int length) => Call(utf8, length, r =>
        {
            long now = 0;
            void Run(string name, int events, bool reliable, params string[] flags)
            {
                var args = new List<string> { "--server", name, "--port", "0" };
                args.AddRange(flags);
                var pier = NetWorlds.CreateServer(name, 30);
                ushort port = Jage.Sessions.Host(pier, ServerSettings.FromArguments(args.ToArray())!);
                var client = NetWorlds.CreateThinClient("sender");
                bool queued = Jage.Sessions.Join(client, "udp://127.0.0.1:" + port);
                void Step() => NetWorlds.Update(now += 33_333_334);
                for (int i = 0; i < 50; ++i) Step();
                ulong before = NetWorlds.Statistics(pier).EventsReceived;
                for (int i = 0; i < events; ++i) queued &= NetEvents.Send(client, new GmEdit(), reliable: reliable);
                for (int i = 0; i < 20; ++i) Step();
                r.Put(name, queued ? client.GetSingleton<NetConnection>().reason.ToString() : "not queued");
                r.Put(name + "Count", NetWorlds.Statistics(pier).EventsReceived - before);
                NetWorlds.Destroy(client);
                NetWorlds.Destroy(pier);
            }
            Run("boundary", 32, true, "--max-events-per-tick", "32", "--command-rate", "30");
            Run("excess", 33, true, "--max-events-per-tick", "32");
            Run("default", 33, true, "--max-events-per-tick", "0", "--reliable-rate", "0", "--reliable-burst", "0", "--command-rate", "0", "--unreliable-rate", "0");
            Run("burst", 5, true, "--reliable-rate", "4", "--reliable-burst", "4");
            Run("unreliable", 3, false, "--unreliable-rate", "2");
            void Invalid(string flag, string value, string field, string bound)
            {
                var pier = NetWorlds.CreateServer(field, 30);
                bool error = false;
                void Hear(int severity, string subsystem, string line) => error |= severity == 3 && line.Contains(field) && line.Contains(bound);
                Application.LogReceived += Hear;
                var settings = ServerSettings.FromArguments(new[] { "--server", field, "--port", "0", flag, value })!;
                r.Put(field, Jage.Sessions.Host(pier, settings) == 0 && error && !pier.TryGetSingletonEntity<NetServerInfo>(out _));
                Application.LogReceived -= Hear;
                NetWorlds.Destroy(pier);
            }
            Invalid("--command-rate", "29", "CommandRate", "30");
            Invalid("--unreliable-rate", "-1", "UnreliableRate", "1");
            Invalid("--reliable-rate", "3", "ReliableRate", "4");
            Invalid("--reliable-burst", "3", "ReliableBurst", "4");
            Invalid("--max-events-per-tick", "1", "MaxEventsPerTick", "2");
            Invalid("--away-seconds", "61", "AwaySeconds", "60");
        });
    }
}
