// source: eastlake2026, own, manual 27 "C# surface"
using System;
using System.Collections.Generic;
using System.Globalization;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using Jage.Collections;
using Jage.Components;
using Jage.Hosting;
using Jage.Native;

namespace Jage
{
    // Replication's C# surface (chapter 27): networked worlds, ghosts, inputs, events, relevancy and lag compensation. The components
    // (NetConnection, NetGhost, NetTime ...) are the engine's, generated into Jage.Components.g.cs; this file adds their behaviour.

    [Flags]
    public enum NetGhostModes : byte { Interpolated = 1, Predicted = 2, OwnerPredicted = 4, All = 7 }

    /// <summary>A ghost type: the same name in the server world and every client world.</summary>
    public struct NetGhostConfig
    {
        public string Name;
        public float Importance;
        public NetGhostModes SupportedModes;
        public NetGhostMode DefaultMode;
        /// <summary>On the server: metres along the ground within which a client gets a ghost of this type, whatever its height; 0 leaves it to the zone's radius.</summary>
        public float EnterRadius;
        /// <summary>Metres along the ground past which a client that has it loses it; at or below EnterRadius it is that and a margin.</summary>
        public float LeaveRadius;
        /// <summary>With an EnterRadius the most metres a ghost may be above or below the player; 0 is any height.</summary>
        public float HeightLimit;
    }

    [Flags]
    public enum NetRoutes : uint { ToServer = 1, ToClients = 2, Both = 3 }

    /// <summary>A pair of a connection id and a ghost id in the relevancy set.</summary>
    public struct NetRelevantPair : IEquatable<NetRelevantPair>
    {
        public int Connection;
        public int Ghost;
        public NetRelevantPair(int connection, int ghost) { Connection = connection; Ghost = ghost; }
        public readonly bool Equals(NetRelevantPair o) => Connection == o.Connection && Ghost == o.Ghost;
        public override readonly bool Equals(object? o) => o is NetRelevantPair p && Equals(p);
        public override readonly int GetHashCode() => HashCode.Combine(Connection, Ghost);
    }

    /// <summary>An address a connection comes from.</summary>
    public readonly struct NetEndpoint
    {
        private readonly string? _host;
        public NetEndpoint(string host, ushort port) { _host = host; Port = port; }
        public bool IsValid => !string.IsNullOrEmpty(_host);
        public string Address => _host == null ? "" : Port == 0 ? _host : _host + ":" + Port.ToString(CultureInfo.InvariantCulture);
        public ushort Port { get; }
        public NetEndpoint WithPort(ushort port) => new(_host ?? "", port);
        /// <summary>This machine over UDP: a client of this process reaches a server listening here in process (chapter 27)</summary>
        public static NetEndpoint LoopbackIpv4 => new("127.0.0.1", 0);
        public static NetEndpoint AnyIpv4 => new("0.0.0.0", 0);
        public override string ToString() => Address;
        internal static NetEndpoint Parse(string text)
        {
            if (text.Length == 0) return default;
            int colon = text.LastIndexOf(':');
            if (colon <= 0) return new NetEndpoint(text, 0);
            string host = text.Substring(0, colon).Trim('[', ']');
            return ushort.TryParse(text.AsSpan(colon + 1), NumberStyles.Integer, CultureInfo.InvariantCulture, out ushort port) ? new NetEndpoint(host, port) : new NetEndpoint(text, 0);
        }
    }

    /// <summary>Which side needs an update. Incompatible includes builds with no known ordering.</summary>
    public enum NetVersionStatus : uint { None, UpdateRequired, ServerOutdated, Incompatible }

    /// <summary>Server, client and thin-client worlds in this process (chapter 27, "Sessions and worlds"). The engine steps every networked world at each host frame's end; a test or a host of its own calls Update.</summary>
    public static unsafe class NetWorlds
    {
        /// <summary>Installs the game's systems into a new networked world for its role: the game's setup sets it.</summary>
        public delegate void Installer(GameSetup setup, NetRole role);
        private static Installer? _install;
        private static Unit? _unit;
        private static readonly Dictionary<ulong, nint> Sims = new();
        private static readonly Dictionary<ulong, Unit> Owners = new();
        private static readonly List<World> Created = new();

        /// <summary>The UDP port local sessions listen on and connect to; 0: a session listens nowhere until the game asks.</summary>
        public static ushort AutoConnectPort { get; set; }

        public static void SetInstaller([CalledPerEvent] Installer install)
        {
            _install = install;
            _unit = GameRunner.Current ?? _unit;
        }

        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            _install = GameHandlers.Drop(_install, owner);
            if (owner == null) _unit = null;
        }

        public static IReadOnlyList<World> All => Created;
        /// <summary>the client and thin-client worlds in creation order, the first server world, the first client world (default when none)</summary>
        public static IReadOnlyList<World> Clients => Created.FindAll(w => w.IsClient());
        public static World Server => Created.Find(w => w.IsServer());
        public static World Client => Created.Find(w => w.IsClient());

        /// <summary>NetProtocolVersion.game of the worlds made from now on: a client of another one is closed with VersionMismatch.</summary>
        public static uint GameVersion { get; set; }
        /// <summary>every world the game runs: the host's world first, then the networked ones in creation order</summary>
        public static IReadOnlyList<World> Every => WorldSims.Worlds();

        /// <summary>The simulation rate of the networked worlds made without one; server and clients must agree.</summary>
        public static uint TickRate { get; set; } = 30;

        public static World CreateServer(string name, uint hz = 0) => Create(NetRole.Server, name, hz);
        public static World CreateClient(string name, uint hz = 0) => Create(NetRole.Client, name, hz);
        public static World CreateThinClient(string name, uint hz = 0) => Create(NetRole.ThinClient, name, hz);

        public static World Create(NetRole role, string name, uint hz = 0)
        {
            if (hz == 0) hz = TickRate;
            using var n = new Utf8(name, stackalloc byte[128]);
            JageSim* sim = Engine.Api->net_world_create((uint)role, n.Ptr, n.Length, hz);
            if (sim == null) return default;
            var world = new World(Engine.Api->sim_world(sim));
            var unit = _unit ?? GameRunner.Current ?? GameRunner.Static;
            Sims[(ulong)world.Handle] = (nint)sim;
            Owners[(ulong)world.Handle] = unit;
            WorldSims.Register(world, sim, unit, name);
            Created.Add(world);
            if (world.TryGetSingletonEntity<NetProtocolVersion>(out var protocol)) world.Get<NetProtocolVersion>(protocol).game = GameVersion;
            var setup = new GameSetup(sim, false, unit);
            Scenes.Install(setup);
            if (_install is { } install)
            {
                using var _ = GameHandlers.Scope(install);
                install(setup, role);
            }
            if (role == NetRole.Server && ServerSettings.Next is { } settings)
            {
                ServerSettings.Next = null;
                if (Sessions.Host(world, settings) == 0)
                {
                    Destroy(world);
                    return default;
                }
            }
            else if (AutoConnectPort != 0 && role == NetRole.Server) Listen(world, "udp://0.0.0.0:" + AutoConnectPort.ToString(CultureInfo.InvariantCulture));
            return world;
        }

        public static Simulation SimulationOf(World world) => world.IsValid && Sims.TryGetValue((ulong)world.Handle, out var s) ? new Simulation((JageSim*)s) : default;

        public static void Destroy(World world)
        {
            if (!world.IsValid) return;
            if (!Sims.Remove((ulong)world.Handle, out var handle)) return;
            var sim = (JageSim*)handle;
            Created.Remove(world);
            WorldSims.Forget(world);
            Scenes.Forget(world);
            Sessions.Forget(world);
            Authority.Forget(world);
            // the systems the game put into this world leave the schedule before the world goes
            if (Owners.Remove((ulong)world.Handle, out var unit)) unit.ReleaseSim(sim);
            Engine.Api->net_world_destroy(sim);
        }

        internal static void ReleaseUnit(Unit unit)
        {
            var mine = new List<World>();
            foreach (var w in Created)
                if (Owners.TryGetValue((ulong)w.Handle, out var u) && u == unit) mine.Add(w);
            // newest first: a game ends its client before its server
            for (int i = mine.Count - 1; i >= 0; --i) Destroy(mine[i]);
            if (_unit == unit)
            {
                _unit = null;
                _install = null;
            }
        }

        /// <summary>the name a world was made with ("Default World" for the host's)</summary>
        public static string NameOf(World world) => WorldSims.Name(world);

        public static NetRole RoleOf(World world) => world.Handle == null ? NetRole.None : (NetRole)Engine.Api->net_world_role(world.Checked);
        public static bool IsServer(this World world) => RoleOf(world) == NetRole.Server;
        public static bool IsClient(this World world) => RoleOf(world) is NetRole.Client or NetRole.ThinClient;
        public static bool IsThinClient(this World world) => RoleOf(world) == NetRole.ThinClient;

        /// <summary>"udp://0.0.0.0:7900" (port 0 picks one) or "loopback"; the port the server got, 0 when refused. Connection approval: nothing streams to a connection before the game adds NetApproved to it.</summary>
        public static bool RequireApproval(World server, bool on) => Engine.Api->net_require_approval(server.Checked, on ? 1 : 0) != 0;
        /// <summary>Allow admitted players in this server world to exchange voice packets.</summary>
        public static bool VoiceRelay(World server, bool enabled) => Engine.Api->net_voice_relay(server.Checked, enabled ? 1 : 0) != 0;

        /// <summary>Allow or block one direction between two connected players. Admission and the relay switch still apply.</summary>
        public static bool VoiceRoute(World server, int speaker, int listener, bool enabled) =>
            Engine.Api->net_voice_route(server.Checked, speaker, listener, enabled ? 1 : 0) != 0;

        // Coordinate space of a server world (Local, Flat, Geodetic): sent in Welcome and used by interest and lag compensation.
        public static bool SetWorldSpace(World server, WorldSpace space) =>
            Engine.Attached && server.Handle != null && Engine.Api->net_server_set_world_space(server.Checked, (uint)space) != 0;

        public static ushort Listen(World server, string endpoint)
        {
            using var e = new Utf8(endpoint, stackalloc byte[128]);
            return (ushort)Engine.Api->net_listen(server.Checked, e.Ptr, e.Length);
        }

        /// <summary>A server of this process ("udp://127.0.0.1:7900" or "loopback"): the process's own token issuer admits the client.</summary>
        public static bool Connect(World client, string endpoint)
        {
            using var e = new Utf8(endpoint, stackalloc byte[128]);
            return Engine.Api->net_connect(client.Checked, e.Ptr, e.Length) != 0;
        }

        /// <summary>Connects a client world to an in-process server through a SimulatedLink driven by the stepped network clock (manuals 25 and 27).</summary>
        public static bool Connect(World client, string endpoint, SimProfile profile) => Connect(client, endpoint, profile, profile, profile.Seed);

        /// <summary>Connects a client world to an in-process server through an asymmetric SimulatedLink; the explicit seed parameter drives both directions (SimProfile.Seed on outgoing/incoming is ignored).</summary>
        public static bool Connect(World client, string endpoint, SimProfile outgoing, SimProfile incoming, ulong seed)
        {
            using var e = new Utf8(endpoint, stackalloc byte[128]);
            double* up = stackalloc double[10];
            double* down = stackalloc double[10];
            PackSimProfile(outgoing, up);
            PackSimProfile(incoming, down);
            return Engine.Api->net_connect_simulated(client.Checked, e.Ptr, e.Length, up, down, seed) != 0;
        }

        /// <summary>Updates the profile of a client world's active SimulatedLink while connected (keeps the link's existing RNG stream, ignoring SimProfile.Seed); false when it has none.</summary>
        public static bool SetSimulatedLink(World client, SimProfile profile) => SetSimulatedLink(client, profile, profile);

        public static bool SetSimulatedLink(World client, SimProfile outgoing, SimProfile incoming)
        {
            if (!Engine.Attached || client.Handle == null) return false;
            double* up = stackalloc double[10];
            double* down = stackalloc double[10];
            PackSimProfile(outgoing, up);
            PackSimProfile(incoming, down);
            return Engine.Api->net_simulated_link_profile(client.Checked, up, down) != 0;
        }

        /// <summary>Reads the outgoing and incoming datagram counters of a client world's SimulatedLink; false when it has none.</summary>
        public static bool SimulatedLinkStatistics(World client, out NetSimStatistics outgoing, out NetSimStatistics incoming)
        {
            outgoing = default;
            incoming = default;
            if (!Engine.Attached || client.Handle == null) return false;
            fixed (NetSimStatistics* up = &outgoing)
            fixed (NetSimStatistics* down = &incoming)
                return Engine.Api->net_simulated_link_stats(client.Checked, (ulong*)up, (ulong*)down) != 0;
        }

        private static void PackSimProfile(in SimProfile p, double* dst)
        {
            dst[0] = p.LatencyMs;
            dst[1] = p.JitterMs;
            dst[2] = p.Loss;
            dst[3] = p.BurstLoss;
            dst[4] = p.BurstLength;
            dst[5] = p.Duplicate;
            dst[6] = p.Reorder;
            dst[7] = p.ReorderMs;
            dst[8] = p.BandwidthKbps;
            dst[9] = p.QueueBytes;
        }

        /// <summary>A server elsewhere, with the connect token its account service issued.</summary>
        public static bool Connect(World client, ReadOnlySpan<byte> token)
        {
            fixed (byte* t = token) return Engine.Api->net_connect_token(client.Checked, t, (uint)token.Length) != 0;
        }

        /// <summary>The same to a named endpoint: wss:// or https:// joins over a web session, which is the only way out of a page and works on a desktop too; any other endpoint is UDP to the token's own addresses.</summary>
        public static bool Connect(World client, string endpoint, ReadOnlySpan<byte> token)
        {
            using var e = new Utf8(endpoint, stackalloc byte[256]);
            fixed (byte* t = token) return Engine.Api->net_connect_endpoint(client.Checked, e.Ptr, e.Length, t, (uint)token.Length) != 0;
        }

        /// <summary>Connect with a token over UDP behind the network simulator (manual 25), each way with its profile; seed drives both ways (SimProfile.Seed is ignored). SwitchServer without profiles keeps it.</summary>
        public static bool Connect(World client, ReadOnlySpan<byte> token, SimProfile outgoing, SimProfile incoming, ulong seed) => SimulatedToken(client, token, 0, 0, outgoing, incoming, seed);

        /// <summary>SwitchServer with the new connection behind the network simulator at these profiles, whatever the old one had; from as in SwitchServer(client, token, from), 0 for none.</summary>
        public static bool SwitchServer(World client, ReadOnlySpan<byte> token, SimProfile outgoing, SimProfile incoming, ulong seed, uint from = 0) =>
            SimulatedToken(client, token, 1, from, outgoing, incoming, seed);

        private static bool SimulatedToken(World client, ReadOnlySpan<byte> token, uint switching, uint from, in SimProfile outgoing, in SimProfile incoming, ulong seed)
        {
            double* up = stackalloc double[10];
            double* down = stackalloc double[10];
            PackSimProfile(outgoing, up);
            PackSimProfile(incoming, down);
            fixed (byte* t = token) return Engine.Api->net_connect_token_simulated(client.Checked, t, (uint)token.Length, switching, from, up, down, seed) != 0;
        }

        /// <summary>A handover to another server: the connection switched in place to the token's server; the own ghosts stay as NetStandIn until the new server's.</summary>
        public static bool SwitchServer(World client, ReadOnlySpan<byte> token)
        {
            fixed (byte* t = token) return Engine.Api->net_switch_server(client.Checked, t, (uint)token.Length) != 0;
        }

        /// <summary>The same with the old server's tick the travelling body is of (ZoneHandover.tick, 0: none): the own body is predicted on through the gap, its commands go to the next server.</summary>
        public static bool SwitchServer(World client, ReadOnlySpan<byte> token, uint from)
        {
            fixed (byte* t = token) return Engine.Api->net_switch_server_from(client.Checked, t, (uint)token.Length, from) != 0;
        }

        /// <summary>The same to the endpoint the handover names (ZoneHandover.Endpoint): wss:// or https:// goes over a web session, which a page needs; any other endpoint is UDP to the token's own addresses.</summary>
        public static bool SwitchServer(World client, string endpoint, ReadOnlySpan<byte> token, uint from = 0)
        {
            byte[] both = [.. token, .. System.Text.Encoding.UTF8.GetBytes(endpoint)];
            return token.Length == 1024 && SwitchServer(client, both, from);
        }

        public static void Disconnect(World client) => Engine.Api->net_disconnect(client.Checked);
        /// <summary>The server learns the reason (VersionMismatch, NotApproved ...).</summary>
        public static bool Disconnect(World client, NetDisconnectReason reason) => Engine.Attached && client.Handle != null && Engine.Api->net_close(client.Checked, (uint)reason) != 0;

        /// <summary>Check after Join, Connect or SwitchServer returns false and after a VersionMismatch disconnect.</summary>
        public static NetVersionStatus VersionStatus(World client) =>
            Engine.Attached && client.Handle != null ? (NetVersionStatus)Engine.Api->net_version_status(client.Checked) : NetVersionStatus.None;

        /// <summary>English player text for the latest ticket or server version refusal. Empty after a new attempt or another close.</summary>
        public static string VersionRefusalText(World client)
        {
            if (!Engine.Attached || client.Handle == null) return string.Empty;
            // the length first, then the text: read once per close, so the one array is the whole cost
            uint len = Engine.Api->net_version_refusal_text(client.Checked, null, 0);
            if (len == 0) return string.Empty;
            var bytes = new byte[len];
            fixed (byte* p = bytes) len = Math.Min(len, Engine.Api->net_version_refusal_text(client.Checked, p, len));
            return System.Text.Encoding.UTF8.GetString(bytes, 0, (int)len);
        }

        /// <summary>A client's ghost, or an entity with <c>DrawnBetweenSteps</c>, as the last step left it, wherever the frame draws it: what a test compares and a message to the server carries. False for an entity without a Transform.</summary>
        public static bool SimulatedPose(World client, Entity ghost, out Vec3 position, out Quat rotation)
        {
            position = default;
            rotation = default;
            if (!Engine.Attached || !client.IsClient()) return false;
            float* v = stackalloc float[7];
            if (Engine.Api->net_simulated_pose(client.Checked, ghost.Id, v) != 0)
            {
                position = new Vec3(v[0], v[1], v[2]);
                rotation = new Quat(v[3], v[4], v[5], v[6]);
                return true;
            }
            // not drawn elsewhere: its Transform is the step's
            if (!client.TryGet<Transform>(ghost, out var at)) return false;
            position = at.position;
            rotation = at.rotation;
            return true;
        }

        /// <summary>The fading offset the frame adds to a predicted ghost's simulated pose; false when it has none.</summary>
        public static bool CorrectionOffset(World client, Entity ghost, out Vec3 position, out Quat rotation)
        {
            float* v = stackalloc float[7];
            bool ok = Engine.Attached && client.Handle != null && Engine.Api->net_correction_offset(client.Checked, ghost.Id, v) != 0;
            position = ok ? new Vec3(v[0], v[1], v[2]) : default;
            rotation = ok ? new Quat(v[3], v[4], v[5], v[6]) : default;
            return ok;
        }

        [ThreadStatic] private static NetConnectionEvent[]? _events;
        /// <summary>The link state changes the world's last receive listed, a connect's or switch's among them (each step's own in a system), valid until the next call on this thread.</summary>
        public static ReadOnlySpan<NetConnectionEvent> ConnectionEvents(World world)
        {
            if (!Engine.Attached || world.Handle == null) return default;
            uint n = Engine.Api->net_connection_events(world.Checked, null, 0);
            if (n == 0) return default;
            if (_events == null || _events.Length < n) _events = new NetConnectionEvent[Math.Max(8, (int)n)];
            fixed (NetConnectionEvent* p = _events) n = Math.Min(n, Engine.Api->net_connection_events(world.Checked, p, (uint)_events.Length));
            return new ReadOnlySpan<NetConnectionEvent>(_events, 0, (int)n);
        }

        /// <summary>A connection's numbers (a client's own connection whatever entity it names); false when it is none.</summary>
        public static bool ConnectionStatistics(World world, Entity connection, out NetConnectionStatistics statistics)
        {
            statistics = default;
            if (!Engine.Attached || world.Handle == null) return false;
            fixed (NetConnectionStatistics* p = &statistics) return Engine.Api->net_connection_stats(world.Checked, connection.Id, p, (uint)sizeof(NetConnectionStatistics)) != 0;
        }

        public static NetStatistics Statistics(World world)
        {
            NetStatistics s = default;
            if (Engine.Attached && world.Handle != null) Engine.Api->net_statistics(world.Checked, (ulong*)&s, 13);
            return s;
        }
        /// <summary>the world's transport receives and sends now without a step (Netcode's receive group, run while the game is paused)</summary>
        public static void Receive(World world) { if (Engine.Attached && world.Handle != null) Engine.Api->net_receive(world.Checked); }

        /// <summary>Steps every networked world: Update() on the current reading, Update(nowNs) moving the process clock as the times move; one stepper a process (Jage.Testing's Frames in a frame test), a time below the newest starts a new base, a second caller is a Warning (manual 27).</summary>
        public static void Update() { if (Engine.Attached) Engine.Api->net_update(0); }
        public static void Update(long nowNs) { if (Engine.Attached) Engine.Api->net_update(nowNs); }

        public static string Stats(World world)
        {
            byte* data = null;
            uint n = Engine.Api->net_stats_snapshot(world.Checked, &data);
            return NativeText.Take(data, n);
        }

        /// <summary>A client's correction table, most corrections first: which field of which component decided each correction of a predicted ghost, how often near the step, the largest difference (manual 27, "Correction attribution"). A line that is no row fails the call: the engine writes every line, so a malformed one is an engine fault, never skipped.</summary>
        public static NetCorrectionField[] Corrections(World client)
        {
            if (!Engine.Attached || client.Handle == null) return Array.Empty<NetCorrectionField>();
            byte* data = null;
            uint n = Engine.Api->net_corrections_snapshot(client.Checked, &data);
            string text = NativeText.Take(data, n);
            if (text.Length == 0) return Array.Empty<NetCorrectionField>();
            string[] lines = text.Split('\n', StringSplitOptions.RemoveEmptyEntries);
            var rows = new NetCorrectionField[lines.Length];
            for (int i = 0; i < lines.Length; ++i)
            {
                string[] c = lines[i].Split('\t');
                if (c.Length != 7) throw new InvalidOperationException("net_corrections_snapshot wrote a line that is no correction row: " + lines[i]);
                rows[i] = new NetCorrectionField(c[0], c[1], c[2], ulong.Parse(c[3], CultureInfo.InvariantCulture), ulong.Parse(c[4], CultureInfo.InvariantCulture),
                                                 double.Parse(c[5], CultureInfo.InvariantCulture), double.Parse(c[6], CultureInfo.InvariantCulture));
            }
            return rows;
        }
        public static bool ResetCorrections(World client) => Engine.Attached && client.Handle != null && Engine.Api->net_corrections_reset(client.Checked) != 0;
        /// <summary>One Info line per correction of this client's predicted ghosts, rate-limited (jage play --net-correction-log: every client's).</summary>
        public static bool SetCorrectionLog(World client, bool on) => Engine.Attached && client.Handle != null && Engine.Api->net_set_correction_log(client.Checked, on ? 1 : 0) != 0;

        /// <summary>Whether a client world draws its ghosts between two steps, on by default (manual 27). Off, Transform holds what the last step left, for a game that smooths its ghosts itself. From the next frame on, before Connect or after; it stays through reconnects. False for a world that is no client.</summary>
        public static bool SetDrawBetweenSteps(World client, bool on) => Engine.Attached && client.Handle != null && Engine.Api->net_draw_between_steps(client.Checked, on ? 1 : 0) >= 0;
        /// <summary>What SetDrawBetweenSteps set, true without a call; false for a world that is no client.</summary>
        public static bool DrawsBetweenSteps(World client) => Engine.Attached && client.Handle != null && Engine.Api->net_draw_between_steps(client.Checked, -1) > 0;
    }

    /// <summary>The bootstrap of a networked game: which worlds a process makes at start. A game derives its own and overrides Initialize; without one the default makes a server and a client world in this process, the client connected over the loopback (a host for local play).</summary>
    public class NetBootstrap
    {
        public static ushort AutoConnectPort { get => NetWorlds.AutoConnectPort; set => NetWorlds.AutoConnectPort = value; }
        public static World CreateServerWorld(string name) => NetWorlds.CreateServer(name);
        public static World CreateClientWorld(string name) => NetWorlds.CreateClient(name);
        public static World CreateThinClientWorld(string name) => NetWorlds.CreateThinClient(name);

        /// <summary>false lets the default worlds be made</summary>
        public virtual bool Initialize(string defaultWorldName)
        {
            CreateDefaultWorlds(defaultWorldName);
            return true;
        }

        /// <summary>A server and a client world, the client joined over the loopback, or over UDP on AutoConnectPort when it is set.</summary>
        public static void CreateDefaultWorlds(string name)
        {
            var server = CreateServerWorld(name + " Server");
            var client = CreateClientWorld(name + " Client");
            if (AutoConnectPort != 0)
            {
                string port = AutoConnectPort.ToString(CultureInfo.InvariantCulture);
                if (NetWorlds.Listen(server, "udp://0.0.0.0:" + port) != 0) NetWorlds.Connect(client, "udp://127.0.0.1:" + port);
            }
            else if (NetWorlds.Listen(server, "loopback") != 0) NetWorlds.Connect(client, "loopback");
        }

        /// <summary>What a networked game's setup calls once: its own bootstrap, else the default worlds.</summary>
        public static void Start(NetBootstrap? custom, string name)
        {
            if (custom == null || !custom.Initialize(name)) CreateDefaultWorlds(name);
        }
    }

    public static unsafe class NetGhosts
    {
        /// <summary>Makes a prefab the template of a ghost type in this world (disabled; a spawn copies it).</summary>
        public static bool RegisterPrefab(World world, Entity prefab, NetGhostConfig config)
        {
            using var n = new Utf8(config.Name ?? "", stackalloc byte[128]);
            uint mode = config.DefaultMode switch { NetGhostMode.Predicted => 1u, NetGhostMode.OwnerPredicted => 2u, _ => 0u };
            mode |= (uint)config.SupportedModes << 8;
            bool own = config.EnterRadius > 0 && world.Exists(prefab), lent = own && !world.Has<NetRelevanceRadius>(prefab);
            if (own)
            {
                var radius = new NetRelevanceRadius { enter_radius = config.EnterRadius, leave_radius = config.LeaveRadius, height_limit = config.HeightLimit };
                if (lent) world.Add(prefab, radius); else world.Get<NetRelevanceRadius>(prefab) = radius;
            }
            bool ok = Engine.Api->net_register_prefab(world.Checked, prefab.Id, n.Ptr, n.Length, mode, config.Importance > 0 ? config.Importance : 1) != 0;
            if (lent) world.Remove<NetRelevanceRadius>(prefab);
            return ok;
        }

        /// <summary>FNV-1a 64 of the name's UTF-8 without its top bit (the wire's ad hoc mark), the engine's ghost type</summary>
        public static ulong TypeOf(string name)
        {
            ulong h = 0xcbf29ce484222325UL;
            foreach (byte b in System.Text.Encoding.UTF8.GetBytes(name)) h = (h ^ b) * 0x100000001b3UL;
            return h & ~(1UL << 63);
        }

        /// <summary>Server: a ghost owned by a connection id (0: the server). Client: a predicted spawn the server's ghost takes over.</summary>
        public static Entity Spawn(World world, string name, int owner = 0) => new(Engine.Api->net_spawn(world.Checked, TypeOf(name), owner));

        /// <summary>The ghost types a world knows, with what one ghost's image holds and what went over the wire.</summary>
        public static NetGhostTypeInfo[] Types(World world)
        {
            if (!Engine.Attached || world.Handle == null) return Array.Empty<NetGhostTypeInfo>();
            uint n = Engine.Api->net_ghost_types(world.Checked, null, 0);
            var records = new GhostTypeRecord[n];
            fixed (GhostTypeRecord* p = records) n = Math.Min(n, Engine.Api->net_ghost_types(world.Checked, p, n));
            var types = new NetGhostTypeInfo[n];
            byte* b = stackalloc byte[256];
            for (int i = 0; i < n; ++i)
            {
                uint len = Engine.Api->net_ghost_type_name(world.Checked, (uint)i, b, 256);
                types[i] = new NetGhostTypeInfo
                {
                    Name = System.Text.Encoding.UTF8.GetString(b, (int)Math.Min(len, 256u)), Type = records[i].Type, Prefab = new Entity(records[i].Prefab),
                    Ghosts = records[i].Ghosts, Bytes = records[i].Bytes, ImageBytes = records[i].ImageBytes, Buffers = records[i].Buffers,
                };
            }
            return types;
        }

        private struct GhostTypeRecord { public ulong Type, Prefab, Ghosts, Bytes; public uint ImageBytes, Buffers; }
    }

    /// <summary>A ghost type of NetGhosts.Types: its prefab, the bytes of a ghost's image and its buffer fields, ghosts and bytes so far.</summary>
    public struct NetGhostTypeInfo
    {
        public string Name;
        public ulong Type;
        public Entity Prefab;
        public ulong Ghosts, Bytes;
        public uint ImageBytes, Buffers;
    }

    /// <summary>A link state change of a connection (NetWorlds.ConnectionEvents, NetDriver.ConnectionEventsForTick). Standing and Resumed on a client: the host's process takes no step, and takes steps again (NetServerStanding, manual 27); a server reads its clients' standing in NetClientStanding and gets no event.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct NetConnectionEvent
    {
        private ulong _connection;
        public int Id;
        public NetLinkState State;
        public NetDisconnectReason Reason;
        public ushort GameCode;  // Disconnected only: the close's game-defined code
        public readonly Entity Connection => new(_connection);
    }

    /// <summary>Impairments for an in-process SimulatedLink (manual 25, "Network simulator"; manual 27, "C# surface").</summary>
    public struct SimProfile
    {
        public double LatencyMs;
        public double JitterMs;
        public double Loss;
        public double BurstLoss;
        public double BurstLength;
        public double Duplicate;
        public double Reorder;
        public double ReorderMs;
        public double BandwidthKbps;
        public uint QueueBytes;
        /// <summary>Seed used by the single-profile NetWorlds.Connect overload; ignored by the explicit-seed Connect overload and SetSimulatedLink.</summary>
        public ulong Seed;

        /// <summary>Named simulator profiles of manual 25: none, lan, wifi, d21, mobile, congested, hostile.</summary>
        public static SimProfile Named(string name, ulong seed = 1) => name switch
        {
            "none" => new SimProfile { BurstLength = 4, ReorderMs = 20, QueueBytes = 64 * 1024, Seed = seed },
            "lan" => new SimProfile { LatencyMs = 0.5, JitterMs = 0.2, BurstLength = 4, QueueBytes = 64 * 1024, Seed = seed },
            "wifi" => new SimProfile { LatencyMs = 3, JitterMs = 4, Loss = 0.005, BurstLoss = 0.002, BurstLength = 3, QueueBytes = 64 * 1024, Seed = seed },
            "d21" => new SimProfile { LatencyMs = 50, Loss = 0.02, BurstLength = 4, QueueBytes = 64 * 1024, Seed = seed },
            "mobile" => new SimProfile { LatencyMs = 40, JitterMs = 20, Loss = 0.01, BurstLoss = 0.005, BurstLength = 4, Duplicate = 0.005, Reorder = 0.01, ReorderMs = 30, BandwidthKbps = 8000, QueueBytes = 64 * 1024, Seed = seed },
            "congested" => new SimProfile { LatencyMs = 30, JitterMs = 2, Loss = 0.005, BurstLength = 4, BandwidthKbps = 1000, QueueBytes = 32 * 1024, Seed = seed },
            "hostile" => new SimProfile { LatencyMs = 80, JitterMs = 40, Loss = 0.10, BurstLoss = 0.02, BurstLength = 5, Duplicate = 0.05, Reorder = 0.10, ReorderMs = 40, BandwidthKbps = 2000, QueueBytes = 48 * 1024, Seed = seed },
            _ => throw new ArgumentException($"unknown simulator profile '{name}'", nameof(name)),
        };
    }

    /// <summary>Datagram counters of one direction of a client's SimulatedLink (manual 25).</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct NetSimStatistics
    {
        public ulong Sent, Delivered, Lost, BurstLost, Duplicated, Reordered, QueueDropped;
    }

    /// <summary>A connection's numbers: replication's ticks and snapshots, the transport's packets.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct NetConnectionStatistics
    {
        public int Id;
        public NetTick NewestInput, NewestSnapshot;
        private uint _pad;
        public ulong Snapshots;
        public double RttMs;
        public ulong PacketsSent, PacketsReceived, PacketsLost, BytesSent, BytesReceived;
        public double Loss;
    }

    /// <summary>One row of a client's correction table; Component is empty and Field names the cause in parentheses for a cause of the whole ghost.</summary>
    public readonly record struct NetCorrectionField(string GhostType, string Component, string Field, ulong First, ulong NearStep, double LargestDifference,
                                                     double Step);

    /// <summary>A world's replication counters; NewestTick is the server's tick or the client's newest snapshot, EventsOverflowClosed counts connections closed for exceeding NetEvents.MaxEventsPerTick.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct NetStatistics
    {
        public ulong Snapshots, SnapshotBytes, Ghosts, Connections, InGame, Commands, EventsSent, EventsReceived, InputsInvalid, InputsRefused, Corrections, NewestTick, EventsOverflowClosed;
    }

    /// <summary>A tick's input in an input history: the input component, press counts as running totals.</summary>
    public struct InputCommand<T> where T : unmanaged
    {
        public NetTick Tick;
        public T Input;
    }

    /// <summary>The input history of an entity for one input component type: what the client sampled per tick and the server received.</summary>
    public readonly unsafe struct InputHistory<T> : IEnumerable<InputCommand<T>> where T : unmanaged, IComponent
    {
        private readonly World _world;
        private readonly ulong _e;
        public InputHistory(World world, Entity entity) { _world = world; _e = entity.Id; }
        public bool IsCreated => _world.IsValid;
        public int Length => (int)Engine.Api->net_input_count(_world.Checked, _e, T.TypeHash);
        /// <summary>Forgets every entry; false when the entity held no history of the type. A client's sampled presses count on from the forgotten ones, a stream written on the server counts from nothing.</summary>
        public bool Clear() => _world.IsValid && Engine.Api->net_input_clear_found(_world.Checked, _e, T.TypeHash) != 0;
        public Enumerator GetEnumerator() => new(this);
        IEnumerator<InputCommand<T>> IEnumerable<InputCommand<T>>.GetEnumerator() => GetEnumerator();
        System.Collections.IEnumerator System.Collections.IEnumerable.GetEnumerator() => GetEnumerator();

        public struct Enumerator : IEnumerator<InputCommand<T>>
        {
            private readonly InputHistory<T> _history;
            private readonly int _length;
            private int _index;
            internal Enumerator(InputHistory<T> history) { _history = history; _length = history.IsCreated ? history.Length : 0; _index = -1; }
            public readonly InputCommand<T> Current => (uint)_index < (uint)_length ? _history[_index] : throw new InvalidOperationException();
            readonly object System.Collections.IEnumerator.Current => Current;
            public bool MoveNext()
            {
                if (_index < _length) ++_index;
                return _index < _length;
            }
            public void Reset() => _index = -1;
            public readonly void Dispose() { }
        }
        public InputCommand<T> this[int index]
        {
            get
            {
                InputCommand<T> c = default;
                uint tick;
                if (Engine.Api->net_input_entry(_world.Checked, _e, T.TypeHash, (uint)index, &tick, &c.Input) == 0) throw new IndexOutOfRangeException();
                c.Tick = new NetTick { value = tick };
                return c;
            }
            set => Add(value);
        }
        /// <summary>The newest entry at or before a tick.</summary>
        public bool GetDataAtTick(NetTick tick, out InputCommand<T> command)
        {
            command = default;
            uint found;
            T value;
            if (Engine.Api->net_input_at(_world.Checked, _e, T.TypeHash, tick.value, &found, &value) == 0) return false;
            command.Tick = new NetTick { value = found };
            command.Input = value;
            return true;
        }
        /// <summary>The entry of its tick, replacing one with the same tick.</summary>
        public void Add(InputCommand<T> command)
        {
            T value = command.Input;
            Engine.Api->net_input_set(_world.Checked, _e, T.TypeHash, command.Tick.value, &value);
        }
        /// <summary>A command stream the game writes itself: the value of a tick, and the newest value at or before a tick.</summary>
        public void AddCommand(NetTick tick, in T value)
        {
            T copy = value;
            Engine.Api->net_input_set(_world.Checked, _e, T.TypeHash, tick.value, &copy);
        }
        public bool GetCommandAtTick(NetTick tick, out T value)
        {
            value = default;
            uint found;
            T read;
            if (Engine.Api->net_input_at(_world.Checked, _e, T.TypeHash, tick.value, &found, &read) == 0) return false;
            value = read;
            return true;
        }
    }

    public static unsafe class NetInputs
    {
        /// <summary>A component that holds a connection's input of each tick: sampled on the owning client, applied on the server.</summary>
        public static void Register<T>() where T : unmanaged, IComponent { if (Engine.Attached) Engine.Api->net_register_input(T.TypeHash); }
        public static InputHistory<T> History<T>(World world, Entity entity) where T : unmanaged, IComponent => new(world, entity);
        /// <summary>On a prefab or an entity: the type becomes an input the entity holds; its history appears with the first input.</summary>
        public static InputHistory<T> Attach<T>(World world, Entity entity) where T : unmanaged, IComponent
        {
            Register<T>();
            if (!world.Has<T>(entity)) world.Add<T>(entity);
            return new InputHistory<T>(world, entity);
        }
    }

    /// <summary>Event entities carry an IComponent with NetEventTarget out and NetEventSource in.</summary>
    public static unsafe class NetEventComponents
    {
        /// <summary>Register a component and its routes before creating the network worlds.</summary>
        public static void Register<T>(NetRoutes routes = NetRoutes.Both) where T : unmanaged, IComponent { if (Engine.Attached) Engine.Api->net_register_event(T.TypeHash, (uint)routes); }
    }

    /// <summary>Send and read IEvent values. The Event attribute supplies the route.</summary>
    public static unsafe class NetEvents
    {
        /// <summary>The server's default per-tick bound on events from one connection (chapter 27); more, beyond what a stall of the route held back, closes the connection with NetDisconnectReason.ProtocolError. A hosted zone's --max-events-per-tick sets another.</summary>
        public const int MaxEventsPerTick = 256;

        /// <summary>Register an event component with its routes.</summary>
        [System.Obsolete("Use NetEventComponents.Register<T>(routes) for event components. Typed events need no registration.")]
        public static void Register<T>(NetRoutes routes = NetRoutes.Both) where T : unmanaged, IComponent
            => NetEventComponents.Register<T>(routes);

        /// <summary>A typed event along its schema route: server to a connection entity or to every connection, client to the server. False queues nothing: a client before it read its welcome (the server spawns its body first) or after the close; send again until true.</summary>
        public static bool Send<T>(World world, in T value, Entity connection = default, bool reliable = true) where T : unmanaged, IEvent
        {
            fixed (T* v = &value) return Engine.Api->net_send_event(world.Checked, T.TypeHash, v, connection.Id, reliable ? 1 : 0) != 0;
        }

        /// <summary>In a system of the world's step: that step's events; elsewhere (the frame, Presentation): every step's since the last read.</summary>
        public static int ReceivedCount(World world) => (int)Engine.Api->net_received_count(world.Checked);

        /// <summary>The index-th typed event when it is a T: in a step that step's, elsewhere every step's since the last read (chapter 27). A Buffer in the value belongs to the world's event: copy its elements to keep them past the world's next update.</summary>
        public static bool Received<T>(World world, int index, out T value, out Entity connection) where T : unmanaged, IEvent
        {
            value = default;
            ulong c = 0;
            T v;
            ulong type = Engine.Api->net_received(world.Checked, (uint)index, &v, (uint)sizeof(T), &c);
            connection = new Entity(c);
            if (type != T.TypeHash) return false;
            value = v;
            return true;
        }

        /// <summary>The same, and whether a Join or switch came before the step that lists it: the server before it sent it (chapter 29).</summary>
        public static bool Received<T>(World world, int index, out T value, out Entity connection, out bool earlierConnection) where T : unmanaged, IEvent
        {
            earlierConnection = false;
            if (!Received(world, index, out value, out connection)) return false;
            earlierConnection = Engine.Api->net_received_earlier(world.Checked, (uint)index) == 1;
            return true;
        }
    }

    /// <summary>The set of the relevancy singleton: pairs of a connection id and a ghost id, read by the next send.</summary>
    public readonly unsafe struct NetRelevancySet
    {
        private readonly World _world;
        internal NetRelevancySet(World world) { _world = world; }
        public void Clear() => Engine.Api->net_relevancy(_world.Checked, 0, 0, 0);
        public bool TryAdd(NetRelevantPair pair, int unused = 1) => Engine.Api->net_relevancy(_world.Checked, 1, pair.Connection, pair.Ghost) != 0;
        public bool Remove(NetRelevantPair pair) => Engine.Api->net_relevancy(_world.Checked, 2, pair.Connection, pair.Ghost) != 0;
        public bool Contains(NetRelevantPair pair) => Engine.Api->net_relevancy(_world.Checked, 3, pair.Connection, pair.Ghost) != 0;
    }

    /// <summary>The time scale of every world a game runs (the host's and each session's, the server's and the client's), so 0 stands them all still (a session pumps its transport meanwhile) and 0.5 halves their ticks.</summary>
    public static class WorldTime
    {
        public static double Scale { get => WorldSims.Scale; set => WorldSims.SetScale(Math.Max(0, value)); }

        /// <summary>The simulation that steps a world: the one it was registered with, else the bound test or host default</summary>
        public static unsafe Simulation Of(World world) => WorldSims.Of(world);
    }

    // The simulation and the unit of every world a game runs: the host's world and the networked ones; and the default world.
    internal static unsafe class WorldSims
    {
        private static readonly Dictionary<ulong, (nint Sim, Unit Unit, string Name)> All = new();
        // the world the host entered the game with and its simulation, held by every unit entered with it; a test's binding over them
        private static World _host, _override;
        private static Simulation _hostSim, _overrideSim;
        private static readonly List<Unit> Holders = new();
        // host worlds entered while one is bound: never the default, their entries leave with their units
        private static readonly List<(ulong Key, nint Sim, Unit Unit)> OtherHosts = new();
        internal static double Scale = 1;  // WorldTime.Scale, which a world registered later takes too

        // set by the test runner while a fixture set-up runs: binds the fixture's world, made at the first question for one
        internal static Action? Missing;
        internal static World Default => _override.IsValid ? _override : Missing == null ? _host : Asked();
        internal static Simulation DefaultSim => _overrideSim.IsValid ? _overrideSim : Missing == null ? _hostSim : AskedSim();
        internal static bool HasDefault => _override.IsValid || _host.IsValid;  // asks without making one
        internal static ulong KnownId => _override.IsValid ? _override.Id : _host.IsValid ? _host.Id : 0;  // the default world's, 0 without one
        private static World Asked() { Missing!(); return _override; }
        private static Simulation AskedSim() { Missing!(); return _overrideSim; }
        internal static void Override(World world) => _override = world;
        internal static void OverrideSim(Simulation simulation) => _overrideSim = simulation;

        internal static void Register(World world, JageSim* sim, Unit unit, string name = "Default World", bool host = false)
        {
            All[(ulong)world.Handle] = ((nint)sim, unit, name);
            if (host)
            {
                if (!_host.IsValid)
                {
                    _host = world;
                    _hostSim = new Simulation(sim);
                }
                if (_host == world)
                {
                    if (!Holders.Contains(unit)) Holders.Add(unit);
                }
                else
                {
                    OtherHosts.Add(((ulong)world.Handle, (nint)sim, unit));
                    Log.Info("managed", "World.Default stays the first host world");
                }
            }
            if (Scale != 1 && Engine.Attached && sim != null) Engine.Api->sim_set_time_scale(sim, Scale);
        }

        internal static bool HasUnitOn(JageSim* sim)
        {
            if (sim == null) return false;
            if (_hostSim.IsValid && _hostSim.Handle == sim && Holders.Count > 0) return true;
            foreach (var other in OtherHosts)
                if (other.Sim == (nint)sim && !other.Unit.Closing) return true;
            foreach (var entry in All.Values)
                if (entry.Sim == (nint)sim && !entry.Unit.Closing) return true;
            return false;
        }

        // A unit is released: the host binding leaves with its last holder, its entry moves to a holder that stays; a second host world's entry goes.
        internal static void Release(Unit unit)
        {
            List<nint>? vacated = null;
            for (int i = OtherHosts.Count - 1; i >= 0; --i)
            {
                if (OtherHosts[i].Unit != unit) continue;
                var removed = OtherHosts[i];
                OtherHosts.RemoveAt(i);
                Unit? remaining = null;
                foreach (var other in OtherHosts)
                    if (other.Key == removed.Key && !other.Unit.Closing) { remaining = other.Unit; break; }
                if (All.TryGetValue(removed.Key, out var e) && e.Unit == unit)
                {
                    if (remaining != null) All[removed.Key] = (e.Sim, remaining, e.Name);
                    else
                    {
                        All.Remove(removed.Key);
                        if (e.Sim != 0) (vacated ??= new List<nint>()).Add(e.Sim);
                    }
                }
            }
            if (Holders.Remove(unit) && _host.IsValid)
            {
                ulong key = (ulong)_host.Handle;
                if (Holders.Count == 0)
                {
                    if (_hostSim.IsValid) (vacated ??= new List<nint>()).Add((nint)_hostSim.Handle);
                    All.Remove(key);
                    _host = default;
                    _hostSim = default;
                }
                else if (All.TryGetValue(key, out var e) && e.Unit == unit) All[key] = (e.Sim, Holders[0], e.Name);
            }
            if (vacated == null) return;
            foreach (nint simPtr in vacated)
                if (!HasUnitOn((JageSim*)simPtr)) SystemBox.ReleaseRuntime((JageSim*)simPtr);
        }

        // The last unit is gone (GameRunner.Exit): no host world and no binding a game set stays.
        internal static void ReleaseAll()
        {
            foreach (var other in OtherHosts) All.Remove(other.Key);
            OtherHosts.Clear();
            if (_host.IsValid) All.Remove((ulong)_host.Handle);
            Holders.Clear();
            _host = default;
            _hostSim = default;
            _override = default;
            _overrideSim = default;
        }

        // A world is destroyed: any registry entry or default binding of it goes, so no default points at a freed world.
        internal static void Destroyed(World world)
        {
            if (!world.IsValid) return;
            All.Remove((ulong)world.Handle);
            if (_host == world)
            {
                Holders.Clear();
                _host = default;
                _hostSim = default;
            }
            if (_override == world)
            {
                _override = default;
                _overrideSim = default;
            }
        }

        // A simulation is destroyed: clear any default binding or registry entry holding it, so no accessor reads a freed simulation.
        internal static void Destroyed(Simulation sim)
        {
            if (!sim.IsValid) return;
            if (_overrideSim.Handle == sim.Handle) _overrideSim = default;
            if (_hostSim.Handle == sim.Handle) _hostSim = default;
            nint raw = (nint)sim.Handle;
            List<ulong>? stale = null;
            foreach (var kv in All) if (kv.Value.Sim == raw) (stale ??= new()).Add(kv.Key);
            if (stale != null) foreach (ulong k in stale) All.Remove(k);
        }

        internal static Simulation Of(World world)
        {
            if (TryGet(world, out var sim, out _)) return new Simulation(sim);
            if (world.IsValid && world == _override && _overrideSim.IsValid) return _overrideSim;
            return DefaultSim;
        }

        internal static void SetScale(double scale)
        {
            Scale = scale;
            if (!Engine.Attached) return;
            foreach (var e in All.Values) if (e.Sim != 0) Engine.Api->sim_set_time_scale((JageSim*)e.Sim, scale);
        }
        internal static void Forget(World world) => All.Remove((ulong)world.Handle);
        internal static bool TryGet(World world, out JageSim* sim, out Unit? unit)
        {
            if (All.TryGetValue((ulong)world.Handle, out var e)) { sim = (JageSim*)e.Sim; unit = e.Unit; return true; }
            sim = null;
            unit = null;
            return false;
        }
        internal static Simulation Host() => _hostSim;
        internal static string Name(World world) => All.TryGetValue((ulong)world.Handle, out var e) ? e.Name : "World";
        internal static List<World> Worlds()
        {
            var worlds = new List<World>(All.Count);
            foreach (var key in All.Keys) worlds.Add(new World((JageWorld*)key));
            return worlds;
        }
    }

    /// <summary>A system the game added to a world, switched on and off from outside (a test turning a client's input system off).</summary>
    public sealed class SystemRef
    {
        private readonly SystemBox _box;
        internal SystemRef(SystemBox box) { _box = box; }
        public bool Enabled { get => !_box.Disabled; set => _box.Disabled = !value; }
        public ISystem? System => _box.Main;
    }

    /// <summary>One group of a world's systems: switched as a whole, and the place to add a system made by hand.</summary>
    public sealed class NetReceiveGroup
    {
        private readonly World _world;
        internal NetReceiveGroup(World world) => _world = world;
        public void Update() => NetWorlds.Receive(_world);
    }

    public sealed unsafe class SystemGroupRef
    {
        private readonly World _world;
        private readonly SystemGroup _group;
        internal SystemGroupRef(World world, SystemGroup group) { _world = world; _group = group; }
        public bool Enabled
        {
            get
            {
                foreach (var b in SystemGroups.Boxes(_world)) if (b.Builder?.SystemGroupValue == _group && b.Disabled) return false;
                return true;
            }
            set { foreach (var b in SystemGroups.Boxes(_world)) if (b.Builder?.SystemGroupValue == _group) b.Disabled = !value; }
        }
        /// <summary>the system goes into this world's schedule at the group and order its Declare names</summary>
        public void AddSystemToUpdateList(ISystem system) => SystemGroups.Add(_world, system);
        /// <summary>the schedule orders by the declared order already</summary>
        public void SortSystems() { }
    }

    public static unsafe class SystemGroups
    {
        internal static List<SystemBox> Boxes(World world)
        {
            var mine = new List<SystemBox>();
            foreach (var b in SystemBox.Live)
                if (Engine.Api->sim_world(b.Sim) == world.Handle) mine.Add(b);
            return mine;
        }

        public static SystemGroupRef Of(World world, SystemGroup group) => new(world, group);
        /// <summary>Netcode's receive group of a networked world: its Update runs the transport without a step</summary>
        public static NetReceiveGroup? Receive(World world) => NetWorlds.RoleOf(world) == NetRole.None ? null : new NetReceiveGroup(world);

        /// <summary>the game's system of a type in this world, null when the world runs none</summary>
        public static SystemRef? Find(World world, Type type)
        {
            foreach (var b in Boxes(world))
                if (b.Main?.GetType() == type || b.Chunk?.GetType() == type) return new SystemRef(b);
            return null;
        }

        public static uint Add(World world, ISystem system)
        {
            if (!WorldSims.TryGet(world, out var sim, out var unit) || unit == null) throw new InvalidOperationException("this world runs no game. Use a game world, or TestRun.World in a test assembly with [assembly: PlayMode] and a game entry point");
            return new GameSetup(sim, false, unit).Add(system);
        }

        public static uint Add(World world, IChunkSystem system)
        {
            if (!WorldSims.TryGet(world, out var sim, out var unit) || unit == null) throw new InvalidOperationException("this world runs no game. Use a game world, or TestRun.World in a test assembly with [assembly: PlayMode] and a game entry point");
            return new GameSetup(sim, false, unit).Add(system);
        }
    }

    // A session id to its world: the singletons carry the id, the ABI takes the world.
    internal static unsafe class NetSessions
    {
        internal static JageWorld* World(ulong session)
        {
            foreach (var w in NetWorlds.All)
                if (w.TryGetSingleton<NetWorldInfo>(out var info) && info.session == session) return w.Handle;
            return null;
        }
    }

    /// <summary>A capsule of a hit rig in its root's space, and the zone a game names (head, torso, limb).</summary>
    public struct HitCapsule { public Vec3 a, b; public float radius; public uint zone; }

    /// <summary>A ghost as it stood at a rewound view: its root pose, and its rig or (rig 0) its sphere. Filled in place by the engine: 64 bytes, the layout of net_lag_gather.</summary>
    [System.Runtime.InteropServices.StructLayout(System.Runtime.InteropServices.LayoutKind.Sequential, Size = 64)]
    public struct HitCandidate { public Entity entity; public Vec3 position; public Quat rotation; public float scale; public uint rig; public float radius; public Vec3 center; }

    public struct RewindHit { public Entity entity; public float distance; public Vec3 point; public uint zone; }
    public struct RewindHitWorld { public Entity entity; public double distance; public Vec3d point; public uint zone; }

    /// <summary>Lag compensation on the server (chapter 27): the world as the client that shot saw it.</summary>
    public static unsafe class NetLag
    {
        public static NetTick ViewTick(World server, Entity shooter) => new() { value = Engine.Api->net_view_tick(server.Checked, shooter.Id) };

        /// <summary>A rig of capsules in a root's space for NetHitRig; its id, 0 when the world is no server.</summary>
        public static uint AddRig(World server, ReadOnlySpan<HitCapsule> capsules)
        {
            if (capsules.Length == 0) return 0;
            float[] segments = new float[capsules.Length * 7];
            uint[] zones = new uint[capsules.Length];
            for (int i = 0; i < capsules.Length; i++)
            {
                HitCapsule c = capsules[i];
                segments[i * 7] = c.a.x; segments[i * 7 + 1] = c.a.y; segments[i * 7 + 2] = c.a.z;
                segments[i * 7 + 3] = c.b.x; segments[i * 7 + 4] = c.b.y; segments[i * 7 + 5] = c.b.z;
                segments[i * 7 + 6] = c.radius;
                zones[i] = c.zone;
            }
            fixed (float* s = segments)
            fixed (uint* z = zones)
                return Engine.Api->net_lag_rig(server.Checked, s, z, (uint)capsules.Length);
        }

        /// <summary>The nearest capsule or sphere a ray hits as the client drew the world: the tick and the fraction from the tick before it.</summary>
        public static bool Raycast(World server, NetTick tick, float fraction, Vec3 origin, Vec3 direction, float maxDistance, out RewindHit hit, Entity ignore = default)
        {
            float* o = stackalloc float[3] { origin.x, origin.y, origin.z };
            float* d = stackalloc float[3] { direction.x, direction.y, direction.z };
            float* data = stackalloc float[4];
            ulong h = 0;
            uint zone = 0;
            bool ok = Engine.Api->net_lag_raycast(server.Checked, tick.value, fraction, o, d, maxDistance, ignore.Id, &h, data, &zone) != 0;
            hit = ok ? new RewindHit { entity = new Entity(h), distance = data[0], point = new Vec3 { x = data[1], y = data[2], z = data[3] }, zone = zone } : default;
            return ok;
        }

        /// <summary>The ghosts whose root stood within reach of a point at the tick and fraction, posed; the count found (more than the span holds when it is short). `used` is the tick the history clamped the view to (64 ticks of history clamp at 62 back).</summary>
        public static int Gather(World server, NetTick tick, float fraction, Vec3 center, float reach, Span<HitCandidate> into, out NetTick used, Entity ignore = default)
        {
            float* c = stackalloc float[3] { center.x, center.y, center.z };
            uint at = 0, n;
            fixed (HitCandidate* p = into)
                n = Engine.Api->net_lag_gather(server.Checked, tick.value, fraction, c, reach, ignore.Id, p, (uint)into.Length, &at);
            used = new NetTick { value = at };
            return (int)n;
        }

        public static bool Raycast(World server, NetTick tick, Vec3 origin, Vec3 direction, float maxDistance, out Entity hit, out float distance, Entity ignore = default)
        {
            float* o = stackalloc float[3] { origin.x, origin.y, origin.z };
            float* d = stackalloc float[3] { direction.x, direction.y, direction.z };
            ulong h = 0;
            float dist = 0;
            bool ok = Engine.Api->net_raycast(server.Checked, tick.value, o, d, maxDistance, ignore.Id, &h, &dist) != 0;
            hit = new Entity(h);
            distance = dist;
            return ok;
        }

        // Double-precision world-space lag compensation (manual 27): full precision at 810 km and geodetic worlds.
        public static bool RaycastWorld(World server, NetTick tick, float fraction, Vec3d origin, Vec3d direction, double maxDistance, out RewindHitWorld hit, Entity ignore = default)
        {
            double* o = stackalloc double[3] { origin.x, origin.y, origin.z };
            double* d = stackalloc double[3] { direction.x, direction.y, direction.z };
            double* data = stackalloc double[4];
            ulong h = 0;
            uint zone = 0;
            bool ok = Engine.Api->net_lag_raycast_world(server.Checked, tick.value, fraction, o, d, maxDistance, ignore.Id, &h, data, &zone) != 0;
            hit = ok ? new RewindHitWorld { entity = new Entity(h), distance = data[0], point = new Vec3d { x = data[1], y = data[2], z = data[3] }, zone = zone } : default;
            return ok;
        }

        public static int OverlapWorld(World server, NetTick tick, float fraction, Vec3d center, double radius, Span<Entity> into, Entity ignore = default)
        {
            double* c = stackalloc double[3] { center.x, center.y, center.z };
            uint cap = (uint)into.Length;
            if (into.Length <= 128)
            {
                ulong* ids = stackalloc ulong[Math.Max(1, into.Length)];
                uint n = Engine.Api->net_lag_overlap_world(server.Checked, tick.value, fraction, c, radius, ignore.Id, cap == 0 ? null : ids, cap);
                uint copy = Math.Min(n, cap);
                for (uint i = 0; i < copy; ++i) into[(int)i] = new Entity(ids[i]);
                return (int)n;
            }
            var buf = new ulong[into.Length];
            fixed (ulong* p = buf)
            {
                uint n = Engine.Api->net_lag_overlap_world(server.Checked, tick.value, fraction, c, radius, ignore.Id, p, cap);
                uint copy = Math.Min(n, cap);
                for (uint i = 0; i < copy; ++i) into[(int)i] = new Entity(p[i]);
                return (int)n;
            }
        }

        public static bool PositionWorld(World server, NetTick tick, float fraction, Entity entity, out Vec3d position)
        {
            double* p = stackalloc double[3];
            bool ok = Engine.Api->net_lag_position_world(server.Checked, tick.value, fraction, entity.Id, p) != 0;
            position = ok ? new Vec3d { x = p[0], y = p[1], z = p[2] } : default;
            return ok;
        }
    }

    // Floating origin control and coordinate conversion (manual 18).
    public static unsafe class FloatingOrigins
    {
        public static bool Attach(Simulation sim, WorldSpace space, Vec3d start = default, double shiftDistance = 1000.0)
        {
            if (!Engine.Attached || sim.Handle == null) return false;
            double* s = stackalloc double[3] { start.x, start.y, start.z };
            return Engine.Api->geo_origin_attach(sim.Handle, (uint)space, s, shiftDistance) != 0;
        }

        public static bool Attach(World world, WorldSpace space, Vec3d start = default, double shiftDistance = 1000.0)
        {
            var sim = NetWorlds.SimulationOf(world);
            return sim.Handle != null && Attach(sim, space, start, shiftDistance);
        }

        public static bool SetFocus(World world, Entity entity) =>
            Engine.Attached && world.Handle != null && Engine.Api->geo_origin_set_focus(world.Checked, entity.Id) != 0;

        public static bool Request(World world, Vec3d position)
        {
            if (!Engine.Attached || world.Handle == null) return false;
            double* p = stackalloc double[3] { position.x, position.y, position.z };
            return Engine.Api->geo_origin_request(world.Checked, p) != 0;
        }

        public static bool SyncTransforms(World world) =>
            Engine.Attached && world.Handle != null && Engine.Api->geo_origin_sync_transforms(world.Checked) != 0;

        public static Vec3d ToWorld(World world, Vec3 local)
        {
            if (!Engine.Attached || world.Handle == null) return new Vec3d(local.x, local.y, local.z);
            float* l = stackalloc float[3] { local.x, local.y, local.z };
            double* o = stackalloc double[3];
            return Engine.Api->geo_origin_to_world(world.Checked, l, o) != 0
                ? new Vec3d(o[0], o[1], o[2])
                : new Vec3d(local.x, local.y, local.z);
        }

        public static Vec3 ToLocal(World world, Vec3d worldPos)
        {
            if (!Engine.Attached || world.Handle == null) return new Vec3((float)worldPos.x, (float)worldPos.y, (float)worldPos.z);
            double* p = stackalloc double[3] { worldPos.x, worldPos.y, worldPos.z };
            float* o = stackalloc float[3];
            return Engine.Api->geo_origin_to_local(world.Checked, p, o) != 0
                ? new Vec3(o[0], o[1], o[2])
                : new Vec3((float)worldPos.x, (float)worldPos.y, (float)worldPos.z);
        }

        /// <summary>a pose of the Transform's frame as a WorldPosition, the same numbers in a world without an origin</summary>
        public static Components.WorldPosition ToWorld(World world, Vec3 position, Quat rotation)
        {
            double* o = stackalloc double[7] { position.x, position.y, position.z, rotation.x, rotation.y, rotation.z, rotation.w };
            if (Engine.Attached && world.Handle != null)
            {
                float* p = stackalloc float[7] { position.x, position.y, position.z, rotation.x, rotation.y, rotation.z, rotation.w };
                _ = Engine.Api->geo_origin_pose_to_world(world.Checked, p, o);
            }
            return new Components.WorldPosition { ecef = new Vec3d(o[0], o[1], o[2]), rotation = new Quatd { x = o[3], y = o[4], z = o[5], w = o[6] } };
        }
    }
}

namespace Jage.Components
{
    public partial struct NetTick : IEquatable<NetTick>
    {
        public static readonly NetTick Invalid = default;
        public NetTick(uint tick) { value = tick == 0 ? 1u : tick; }
        public readonly bool IsValid => value != 0;
        /// <summary>the tick as a number; only meaningful for a valid tick</summary>
        public readonly uint Index => value;
        public readonly int TicksSince(NetTick older) => (int)(value - older.value);
        public readonly bool IsNewerThan(NetTick other) => TicksSince(other) > 0;
        public void Increment() { value = value == uint.MaxValue ? 1u : value + 1; }
        public void Decrement() { value = value <= 1 ? uint.MaxValue : value - 1; }
        public void Add(uint ticks) { for (uint i = 0; i < ticks; ++i) Increment(); }
        public void Subtract(uint ticks) { for (uint i = 0; i < ticks; ++i) Decrement(); }
        public readonly bool Equals(NetTick other) => value == other.value;
        public override readonly bool Equals(object? o) => o is NetTick t && t.value == value;
        public override readonly int GetHashCode() => (int)value;
        public static bool operator ==(NetTick a, NetTick b) => a.value == b.value;
        public static bool operator !=(NetTick a, NetTick b) => a.value != b.value;
        public override readonly string ToString() => IsValid ? value.ToString(CultureInfo.InvariantCulture) : "invalid";
        public readonly FixedString32Bytes ToFixedString() => new(ToString());
    }

    /// <summary>A press inside an input component: Set() in the frame a key goes down; the netcode carries running counts, so no press is lost.</summary>
    public partial struct InputPress
    {
        public readonly uint Count => count;
        public readonly bool IsSet => count > 0;
        public void Set() { ++count; }
    }

    public unsafe partial struct NetRelevancy
    {
        public readonly NetRelevancySet Set => new(new World(NetSessions.World(session)));
    }

    public partial struct NetDriver
    {
        /// <summary>The link state changes of this tick (NetWorlds.ConnectionEvents).</summary>
        public readonly unsafe ReadOnlySpan<NetConnectionEvent> ConnectionEventsForTick => NetWorlds.ConnectionEvents(new World(NetSessions.World(session)));

        /// <summary>A server listens on an endpoint (port 0 picks one); the port it got, 0 when refused.</summary>
        public readonly unsafe ushort Listen(NetEndpoint endpoint) => NetWorlds.Listen(new World(NetSessions.World(session)), "udp://" + endpoint.Address + (endpoint.Port == 0 ? ":0" : ""));

        /// <summary>A client world connects to a server of this process at the endpoint.</summary>
        public readonly bool Connect(World client, NetEndpoint endpoint) => NetWorlds.Connect(client, "udp://" + endpoint.Address);

        /// <summary>A client world connects to a server of this process through a SimulatedLink on the stepped clock.</summary>
        public readonly bool Connect(World client, NetEndpoint endpoint, SimProfile profile) => NetWorlds.Connect(client, "udp://" + endpoint.Address, profile);

        /// <summary>A client's connection closes at once: the close goes out with the call.</summary>
        public readonly unsafe void Disconnect(in NetConnection connection)
        {
            JageWorld* w = NetSessions.World(session);
            if (w != null) Engine.Api->net_disconnect(w);
        }

        /// <summary>The address a server connection comes from, a page's too: the machine it plays on, behind a proxy as the proxy names it (chapter 25).</summary>
        public readonly unsafe NetEndpoint GetRemoteEndPoint(in NetConnection connection)
        {
            JageWorld* w = NetSessions.World(session);
            if (w == null) return default;
            byte* b = stackalloc byte[128];
            uint n = Engine.Api->net_remote_address(w, connection.slot, b, 128);
            return NetEndpoint.Parse(System.Text.Encoding.UTF8.GetString(b, (int)Math.Min(n, 128u)));
        }
    }
}
