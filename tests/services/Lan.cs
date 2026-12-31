// Play in the local network from C# (manual 29): host with a name, search, join by code, each refusal, and a host whose main thread stands.
using System;
using System.Collections.Generic;
using System.Globalization;
using System.Net;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Text;
using Jage;
using Jage.Components;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        private sealed class LanScene : IDisposable
        {
            public readonly World Server = NetWorlds.CreateServer("lan harbour");
            public readonly List<World> Guests = new();
            public readonly ushort Search = Unused();
            public readonly StringBuilder Log = new();
            public ushort Port;
            private long _now;

            public LanScene(ServerSettings settings) : this()
            {
                settings.DiscoveryPort = Search;
                Port = Jage.Sessions.Host(Server, settings);
            }

            // a host of the test program that soon listens again after a wrong code
            public LanScene(uint code) : this() =>
                Port = ushort.Parse(ModuleServices.Request(Server, "lan_host", "{\"discovery\": " + Search.ToString(CultureInfo.InvariantCulture) + ", \"code\": " + code.ToString(CultureInfo.InvariantCulture) + "}"), CultureInfo.InvariantCulture);

            private LanScene()
            {
                Application.LogReceived += Hear;
                Player(Server);
            }

            public World Guest(string name)
            {
                var guest = NetWorlds.CreateClient(name);
                Player(guest);
                Guests.Add(guest);
                return guest;
            }

            public void Step()
            {
                NetWorlds.Update(_now += 1_000_000_000L / 30);
                System.Threading.Thread.Sleep(1);
            }

            // steps until `done`, for a minute at most; the steps taken
            public int Until(Func<bool> done)
            {
                int steps = 0;
                for (var clock = System.Diagnostics.Stopwatch.StartNew(); !done() && clock.Elapsed.TotalSeconds < 60; ++steps) Step();
                return steps;
            }

            public LanJoinState Ends(World guest)
            {
                Until(() => Jage.Sessions.LanJoin(guest) is not (LanJoinState.Asking or LanJoinState.Connecting));
                return Jage.Sessions.LanJoin(guest);
            }

            public bool Logged(uint code)
            {
                lock (Log) return Log.ToString().Contains(code.ToString(CultureInfo.InvariantCulture), StringComparison.Ordinal);
            }

            public void Dispose()
            {
                foreach (var guest in Guests) NetWorlds.Destroy(guest);
                NetWorlds.Destroy(Server);
                Application.LogReceived -= Hear;
            }

            private void Hear(int severity, string subsystem, string line) { lock (Log) Log.Append(subsystem).Append(": ").Append(line).Append('\n'); }

            private static void Player(World world)
            {
                var prefab = world.Create<Transform>();
                world.Set(prefab, new Transform { rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
                world.Add<NetActor>(prefab);
                NetGhosts.RegisterPrefab(world, prefab, new NetGhostConfig { Name = "services.lan.player", Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.OwnerPredicted });
                if (world.IsServer()) world.Set(world.Create<NetPlayerPrefab>(), new NetPlayerPrefab { prefab = prefab });
            }

            public static ushort Unused()
            {
                using var socket = new Socket(AddressFamily.InterNetwork, SocketType.Dgram, ProtocolType.Udp);
                socket.Bind(new IPEndPoint(IPAddress.Any, 0));
                return (ushort)((IPEndPoint)socket.LocalEndPoint!).Port;
            }
        }

        private static bool Steers(World client)
        {
            using var connections = client.Query<NetConnection>();
            using var found = connections.CollectEntities(Jage.Collections.Allocator.Temp);
            if (found.Length != 1) return false;
            Entity target = client.Read<NetCommandTarget>(found[0]).target;
            return client.Has<NetActor>(target) && client.Has<NetOwnedLocally>(target);
        }

        [UnmanagedCallersOnly]
        public static int LanFindAndJoin(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var scene = new LanScene(new ServerSettings { Name = "lan harbour", Port = 0, Lan = "Ada's harb\u00f6ur" });
            var guest = scene.Guest("lan guest");
            uint code = Jage.Sessions.JoinCode(scene.Server);
            r.Put("hosted", scene.Port != 0 && scene.Port != scene.Search && code is >= 100000 and <= 999999 && Jage.Sessions.JoinCode(guest) == 0);
            var search = Jage.Sessions.FindLan(scene.Search, 60000);
            bool before = search.Running && search.Games.Count == 0;
            scene.Until(() => search.Games.Count != 0);
            var games = search.Games;
            search.Cancel();
            r.Put("found", before && games.Count == 1 && games[0].Name == "Ada's harb\u00f6ur" && games[0].Players == 0 && games[0].MostPlayers > 0 && !search.Running && ReferenceEquals(search.Games, games));
            if (games.Count == 0) return;
            r.Put("before", Jage.Sessions.LanJoin(guest).ToString());
            r.Put("starts", Jage.Sessions.Join(guest, games[0], code) && !Jage.Sessions.IsJoined(guest));
            r.Put("joined", scene.Ends(guest) + " " + Jage.Sessions.IsJoined(guest));
            scene.Until(() => Steers(guest));
            r.Put("steers", Steers(guest));
            // the host's own player needs no code
            var own = scene.Guest("lan owner");
            r.Put("own", Jage.Sessions.Join(own, "udp://127.0.0.1:" + scene.Port.ToString(CultureInfo.InvariantCulture)) && scene.Until(() => Jage.Sessions.IsJoined(own)) >= 0 && Jage.Sessions.IsJoined(own));
            r.Put("code_in_log", scene.Logged(code));
        });

        [UnmanagedCallersOnly]
        public static int LanRefusals(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var scene = new LanScene(new ServerSettings { Name = "lan harbour", Port = 0, MaxClients = 1, Lan = "Harbour", JoinCode = 424242 });
            var game = LanGame.At("127.0.0.1:" + scene.Search.ToString(CultureInfo.InvariantCulture))!;
            var guest = scene.Guest("lan guest");
            r.Put("wrong", Jage.Sessions.Join(guest, game, 171717) + " " + scene.Ends(guest) + " " + Jage.Sessions.IsJoined(guest));
            r.Put("silent", Jage.Sessions.Join(guest, LanGame.At("127.0.0.1:" + LanScene.Unused().ToString(CultureInfo.InvariantCulture))!, 424242) + " " + scene.Ends(guest));
            r.Put("right", Jage.Sessions.Join(guest, game, Jage.Sessions.JoinCode(scene.Server)) + " " + scene.Ends(guest));
            var late = scene.Guest("late guest");
            r.Put("full", Jage.Sessions.Join(late, game, 424242) + " " + scene.Ends(late) + " " + Jage.Sessions.IsJoined(late));
            string log;
            lock (scene.Log) log = scene.Log.ToString();
            r.Put("told", log.Contains("it refused the join code", StringComparison.Ordinal) && log.Contains("it does not answer", StringComparison.Ordinal) && log.Contains("it is full", StringComparison.Ordinal));
            r.Put("code_in_log", scene.Logged(171717) || scene.Logged(424242));
            r.Put("addresses", LanGame.At("10.0.0.5")?.Address + " " + LanGame.At(" 10.0.0.2:5000 ")?.Address + " " + (LanGame.At("harbour") ?? LanGame.At("5") ?? LanGame.At("1.2.3.4:0") ?? LanGame.At("1.2.3.4:x") ?? LanGame.At(null))?.Address);
        });

        // the host replaces its code after wrong ones: what JoinCode answers lets the next guest in
        [UnmanagedCallersOnly]
        public static int LanCodeChanges(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var scene = new LanScene(424242);
            var game = LanGame.At("127.0.0.1:" + scene.Search.ToString(CultureInfo.InvariantCulture))!;
            var guest = scene.Guest("lan guest");
            scene.Until(() =>
            {
                if (Jage.Sessions.JoinCode(scene.Server) != 424242) return true;
                if (Jage.Sessions.LanJoin(guest) is not (LanJoinState.Asking or LanJoinState.Connecting)) Jage.Sessions.Join(guest, game, 171717);
                return false;
            });
            uint fresh = Jage.Sessions.JoinCode(scene.Server);
            r.Put("changed", fresh != 424242 && fresh is >= 100000 and <= 999999);
            LanJoinState state = LanJoinState.Waits;
            for (int i = 0; i < 40 && state != LanJoinState.Joined; ++i) state = Jage.Sessions.Join(guest, game, fresh) ? scene.Ends(guest) : LanJoinState.None;
            r.Put("joined", state.ToString());
            r.Put("code_in_log", scene.Logged(fresh));
        });

        // frames go on while a search and a join that nobody answers run; the join asks on until the game gives it up
        [UnmanagedCallersOnly]
        public static int LanFrames(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var guest = NetWorlds.CreateClient("lan guest");
            using var silent = new Socket(AddressFamily.InterNetwork, SocketType.Dgram, ProtocolType.Udp);
            silent.Bind(new IPEndPoint(IPAddress.Loopback, 0));
            ushort port = (ushort)((IPEndPoint)silent.LocalEndPoint!).Port;
            long now = 0;
            int Frames(Func<bool> running)
            {
                int frames = 0;
                for (; running() && frames < 100000; ++frames)
                {
                    NetWorlds.Update(now += 1_000_000_000L / 30);
                    System.Threading.Thread.Sleep(1);
                }
                return frames;
            }
            var search = Jage.Sessions.FindLan(port, 1000);
            r.Put("search_frames", Frames(() => search.Running));
            r.Put("found", search.Games.Count);
            Jage.Sessions.Join(guest, LanGame.At("127.0.0.1:" + port.ToString(CultureInfo.InvariantCulture))!, 424242);
            var asking = System.Diagnostics.Stopwatch.StartNew();
            r.Put("join_frames", Frames(() => Jage.Sessions.LanJoin(guest) == LanJoinState.Asking && asking.Elapsed.TotalSeconds < 3));
            r.Put("join", Jage.Sessions.LanJoin(guest).ToString());
            NetWorlds.Disconnect(guest);
            r.Put("given_up", Jage.Sessions.LanJoin(guest).ToString());
            NetWorlds.Destroy(guest);
        });

        // `lan_guest` is a session of the test program, another process to the host; while it stands in there, the host's main thread does
        [UnmanagedCallersOnly]
        public static int LanStandingHost(byte* utf8, int length) => Call(utf8, length, r =>
        {
            static string Guest(string request) => ModuleServices.Request(null, "lan_guest", request).ReplaceLineEndings(" ");
            var server = NetWorlds.CreateServer("lan harbour");
            ushort search = LanScene.Unused();
            r.Put("hosted", Jage.Sessions.Host(server, new ServerSettings { Name = "lan harbour", Port = 0, Lan = "Harbour", DiscoveryPort = search }) != 0);
            string Asks() => Guest("{\"port\": " + search.ToString(CultureInfo.InvariantCulture) + ", \"code\": " + Jage.Sessions.JoinCode(server).ToString(CultureInfo.InvariantCulture) + "}");
            r.Put("asks", Asks());
            // no frame of the host for 3 s after it listens
            string Held()
            {
                string state = "state 1";
                for (var clock = System.Diagnostics.Stopwatch.StartNew(); clock.Elapsed.TotalSeconds < 3 || (state == "state 1" && clock.Elapsed.TotalSeconds < 60); System.Threading.Thread.Sleep(1))
                {
                    state = Guest("{}");
                    if (state == "state 8" && Asks() == "True") state = "state 1";  // the loopback held the exchange up
                }
                return state;
            }
            r.Put("held", Held());
            string Plays()
            {
                string state = "";
                for (var clock = System.Diagnostics.Stopwatch.StartNew(); state != "joined" && clock.Elapsed.TotalSeconds < 60; System.Threading.Thread.Sleep(1))
                {
                    NetWorlds.Update((long)(System.Diagnostics.Stopwatch.GetTimestamp() * (1e9 / System.Diagnostics.Stopwatch.Frequency)));
                    state = Guest("{}");
                }
                return state;
            }
            r.Put("joined", Plays());
            r.Put("stands", Guest("{\"stand\": true}"));
            r.Put("after", Plays());
            using (var guests = server.Query<NetApproved>()) r.Put("guests", guests.EntityCount);
            Guest("{\"end\": true}");
            NetWorlds.Destroy(server);
        });

        [UnmanagedCallersOnly]
        public static int LanArguments(byte* utf8, int length) => Call(utf8, length, r =>
        {
            string log = "";
            void Hear(int severity, string subsystem, string line) => log += line + "\n";
            Application.LogReceived += Hear;
            var s = ServerSettings.FromArguments(new[] { "--server", "harbour", "--port", "0", "--lan", "Ada's harbour", "--join-code", "424242", "--discovery-port", "47801" })!;
            r.Put("read", s.Lan + " " + s.JoinCode.ToString(CultureInfo.InvariantCulture) + " " + s.DiscoveryPort.ToString(CultureInfo.InvariantCulture));
            r.Put("none", ServerSettings.FromArguments(new[] { "--server", "harbour" })!.Lan ?? "null");
            var server = NetWorlds.CreateServer("harbour");
            string Refused(ServerSettings settings) => Jage.Sessions.Host(server, settings) == 0 && !server.TryGetSingletonEntity<NetServerInfo>(out _) ? "refused" : "hosted";
            r.Put("bad_code", Refused(ServerSettings.FromArguments(new[] { "--server", "harbour", "--port", "0", "--lan", "x", "--join-code", "31337" })!));
            r.Put("code_in_log", log.Contains("31337", StringComparison.Ordinal));
            r.Put("no_name", Refused(new ServerSettings { Name = "harbour", Port = 0, JoinCode = 424242 }));
            r.Put("local", Jage.Sessions.HostLocal(server, new ServerSettings { Name = "harbour", Lan = "x" }) ? "hosted" : "refused");
            using var taken = new Socket(AddressFamily.InterNetwork, SocketType.Dgram, ProtocolType.Udp);
            taken.Bind(new IPEndPoint(IPAddress.Any, 0));
            var hosts = new ServerSettings { Name = "harbour", Port = 0, Lan = "x", DiscoveryPort = (ushort)((IPEndPoint)taken.LocalEndPoint!).Port };
            r.Put("taken", Jage.Sessions.Host(server, hosts) == 0 && log.Contains("cannot bind the discovery port", StringComparison.Ordinal));
            hosts.DiscoveryPort = LanScene.Unused();
            r.Put("again", Jage.Sessions.Host(server, hosts) != 0);
            Application.LogReceived -= Hear;
            NetWorlds.Destroy(server);
        });
    }
}
