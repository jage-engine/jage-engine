// source: own, manual 27 "Sessions, connections and the bootstrap"
using System;
using System.Collections.Generic;
using System.Linq;
using System.Globalization;
using System.Runtime.Loader;
using Jage.Components;
using Jage.Native;

namespace Jage
{
    // Hosting's C# surface (chapter 29); its components are the engine's.

    /// <summary>The options of a server's command line that an engine module or a game reads itself (ServerSettings.Parsers; chapter 29).</summary>
    public abstract class ServerOptions
    {
        /// <summary>Every option of the parser, each with its leading dashes: none of them counts as unknown.</summary>
        public abstract IReadOnlyCollection<string> Names { get; }
        /// <summary>The settings this line asks for with the parser's own options read, null when the line asks for none; FromArguments reads the options of every server into them.</summary>
        public abstract ServerSettings? Read(string[] args);
    }

    /// <summary>The names of the options a game reads itself (ServerSettings.GameOptions); the ones a game added go with it when it leaves.</summary>
    public sealed class GameOptionNames
    {
        private readonly List<(string Name, Unit? Owner)> _names = new();

        internal GameOptionNames() { }

        /// <summary>Names one option, with its leading dashes.</summary>
        public void Add(string name) { if (!_names.Contains((name, Unit.Creating))) _names.Add((name, Unit.Creating)); }
        public bool Remove(string name) => _names.RemoveAll(n => n.Name == name) > 0;
        public bool Contains(string name) => _names.Exists(n => n.Name == name);

        internal void Release(Unit? unit) => _names.RemoveAll(n => unit == null || n.Owner == unit);
    }

    /// <summary>How a server world is hosted and what runs it (chapter 33); empty texts leave a feature off.</summary>
    public class ServerSettings
    {
        public string Name = "server";
        /// <summary>Who runs the hosted world: a module's provider, which its settings class names, or null for the open server (chapter 33, "Hosted server").</summary>
        public string? Provider;
        /// <summary>The store the open server reads its streamed world from and Sessions.CaptureWorld writes for; it stays open until the server's world ends.</summary>
        public KeyValueStore? Save;
        public ushort Port = Sessions.DefaultPort;
        /// <summary>Transport slots, 1 to 65535. Zero selects 64.</summary>
        public int MaxClients;
        /// <summary>Kilobits per second for each connection, zero for congestion control alone.</summary>
        public int BandwidthKbps;
        /// <summary>Messages per second per connection. Zero selects 480 commands, 480 unreliable or 2048 reliable.</summary>
        public int CommandRate, UnreliableRate, ReliableRate;
        /// <summary>Reliable messages held as burst credit and events allowed each tick. Zero selects 8192 and 256.</summary>
        public int ReliableBurst, MaxEventsPerTick;
        /// <summary>How long an admitted player whose phone put the game in the background keeps the place, 1 to 60 seconds. Zero selects 20, and 60 where a player hosts.</summary>
        public int AwaySeconds;
        /// <summary>Numeric IP:port entries accepted in connect tokens. An empty list skips the server address check.</summary>
        public List<string> PublicAddresses = new();
        /// <summary>Hosts in the local network under this name, which players see in Sessions.FindLan (its first 64 bytes); null for a server that is not looked for.
        /// Players join with the code of Sessions.JoinCode and nobody else gets in, so PublicAddresses stays empty (chapter 29, "Play in the local network").</summary>
        public string? Lan;
        /// <summary>The six digits a Lan host starts with, 100000 to 999999; zero draws them, which a game that shows them to a person wants.</summary>
        public uint JoinCode;
        /// <summary>The UDP port a Lan host answers searches and joins on, beside Port. Zero selects 47800, where Sessions.FindLan looks.</summary>
        public ushort DiscoveryPort;
        /// <summary>Ports for pages beside the UDP port, 0 for any free one, null for none (chapter 29, "Let browsers join"): plain WebSocket for a TLS proxy in front of the server, and WebTransport with its own certificate.</summary>
        public ushort? WebSocketPort, WebTransportPort;
        /// <summary>The interface of the WebSocket port, which has no TLS: this machine alone unless a proxy on another machine has to reach it.</summary>
        public string WebSocketBind = "127.0.0.1";
        /// <summary>Numeric addresses of TLS proxies on other machines. Each proxy adds the player's address to X-Forwarded-For, which tells the players behind it apart.</summary>
        public List<string> WebProxies = new();
        /// <summary>What a web listener checks, neither list may be empty: the names pages address the server by, and the origins of those pages, as in https://play.example. The one entry "*" switches a check off.</summary>
        public List<string> WebHosts = new(), WebOrigins = new();
        /// <summary>WebTransport's PEM certificate chain (P-256) and its PEM key file; null makes a self-signed one for 14 days, whose hash the log names for the page to pin.</summary>
        public string? WebCertificate, WebCertificateKey;
        public string? Origin, Project;
        public string? Authority, AuthorityFile;
        /// <summary>The guest spawn of a streamed world; null leaves it unset (a module that divides the world may want it in its own part).</summary>
        public Vec3? Spawn;
        /// <summary>A server build the streamed world's packages are read from; null bakes them from Project.</summary>
        public string? Content;
        public float KillY = float.NaN;
        /// <summary>Seconds a body whose connection was lost waits for a login of its character; 0 leaves at once.</summary>
        public double Linger;
        /// <summary>Seconds for the game to prepare a drain. Zero captures immediately.</summary>
        public double DrainNotice;
        /// <summary>How long an admission with a record waits for the chunk of its pose to activate (manual 33, "Streamed worlds"); 0 keeps 60 s.</summary>
        public double ArrivalWait;
        /// <summary>Over a server build an admission waits until its client runs the server's content release (chapter 33); false admits without it.</summary>
        public bool ReleaseGate = true;
        /// <summary>How long an admission waits for that, 1 to 3600 s, and the wait between fetches of a release whose cached packages were damaged or missing, 0.1 to 3600 s; 0 keeps 60 s and 10 s.</summary>
        public double ReleaseWait, ContentRetry;
        /// <summary>What a client may send before its admission is decided (chapter 29); 0 keeps the engine's 256 events, 65536 bytes and 64 admission events.</summary>
        public int HeldEvents, HeldBytes, AdmissionEvents;
        /// <summary>The server's world: a world document streamed around the players, or a scene document loaded whole.</summary>
        public string? World;
        public List<string> Warm = new();

        /// <summary>What reads a module's options off a server's command line; a module adds its own, and a parser of a game's code goes with the game.</summary>
        public static readonly List<ServerOptions> Parsers = new();
        /// <summary>The options the game reads itself, each with its leading dashes: add them before FromArguments, which notes every other one it does not know.</summary>
        public static readonly GameOptionNames GameOptions = new();
        /// <summary>The options of the command line nobody knows: Sessions.Host refuses settings that hold any and names them.</summary>
        public IReadOnlyList<string> UnknownOptions { get; private set; } = Array.Empty<string>();

        private static readonly HashSet<string> Known = new(StringComparer.Ordinal)
        {
            "--server", "--port", "--max-clients", "--bandwidth-kbps", "--command-rate", "--unreliable-rate", "--reliable-rate", "--reliable-burst", "--max-events-per-tick", "--away-seconds", "--public", "--origin",
            "--project", "--world", "--content", "--warm", "--spawn", "--authority", "--kill-y", "--drain-notice", "--linger", "--arrival-wait", "--held-events", "--held-bytes", "--admission-events",
            "--no-release-gate", "--release-wait", "--content-retry", "--websocket", "--websocket-bind", "--web-proxy", "--webtransport", "--web-host", "--web-origin", "--cert", "--cert-key",
            "--lan", "--join-code", "--discovery-port",
        };

        private List<string>? _refused;
        /// <summary>Notes a value of the command line that cannot be read: Sessions.Host refuses the settings and logs it.</summary>
        protected internal void Refuse(string why) => (_refused ??= new()).Add(why);
        internal string? RefusedValue => _refused == null ? null : string.Join(", ", _refused);

        /// <summary>Reads an option's number into a setting and refuses one that is missing or no finite number. Where 0 leaves the setting to the engine, zero is false and a 0 on the line is refused too; the range is the server's to check.</summary>
        protected internal void Number<T>(string[] args, string option, ref T setting, bool zero = true) where T : struct, System.Numerics.INumberBase<T>
        {
            if (!SessionBootstrap.Flag(args, option)) return;
            string? text = SessionBootstrap.Arg(args, option);
            if (text == null) Refuse(option + " needs a value");
            else if (!T.TryParse(text, NumberStyles.Float, CultureInfo.InvariantCulture, out T value) || !T.IsFinite(value) || (!zero && T.IsZero(value))) Refuse(option + " does not take " + text);
            else setting = value;
        }

        /// <summary>Reads an option's text into a setting and refuses one without a value: a server that asked for a store never runs without it.</summary>
        protected internal void Text(string[] args, string option, ref string? setting)
        {
            if (!SessionBootstrap.Flag(args, option)) return;
            string? text = SessionBootstrap.Arg(args, option);
            if (string.IsNullOrEmpty(text)) Refuse(option + " needs a value");
            else setting = text;
        }

        private static bool Coordinate(string text, out float value) => float.TryParse(text, NumberStyles.Float, CultureInfo.InvariantCulture, out value) && float.IsFinite(value);

        /// <summary>Writes a number a game set; one that is not finite goes as text, so the server refuses it by its key.</summary>
        protected internal static void WriteNumber(System.Text.Json.Utf8JsonWriter w, string key, double value)
        {
            if (double.IsFinite(value)) w.WriteNumber(key, value);
            else w.WriteString(key, value.ToString(CultureInfo.InvariantCulture));
        }

        /// <summary>What keeps the server from being hosted with these settings, null when nothing does; a module checks its own here.</summary>
        protected internal virtual string? Problem() => null;
        /// <summary>The settings of the provider by their names in the engine, only the ones that are set: a name nobody knows refuses the server.</summary>
        protected internal virtual void Write(System.Text.Json.Utf8JsonWriter w) { }

        /// <summary>The settings the next server world NetWorlds creates is hosted with; taken by that world.</summary>
        public static ServerSettings? Next
        {
            get => _next;
            set { _next = value; _nextOwner = Unit.Creating; }
        }
        private static ServerSettings? _next;
        private static Unit? _nextOwner;

        // what a unit set by name or value goes with it (manual 22, "Runtime statics")
        internal static void Release(Unit? unit)
        {
            GameOptions.Release(unit);
            if (unit == null || _nextOwner == unit) { _next = null; _nextOwner = null; }
        }

        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            Parsers.RemoveAll(p => owner == null || GameHandlers.Made(owner, p));
            if (owner == null) Release(null);
            else if (_next != null && GameHandlers.Made(owner, _next)) { _next = null; _nextOwner = null; }
        }

        private static int Limit(string[] args, string name)
        {
            if (!SessionBootstrap.Flag(args, name)) return 0;
            return int.TryParse(SessionBootstrap.Arg(args, name), NumberStyles.Integer, CultureInfo.InvariantCulture, out int n) ? n : -1;
        }

        private static string Unnamed(List<string> unknown)
        {
            string text = "the command line names no server, so this process hosts none. Write the server's name after a -- of its own: jage serve <project> -- --server <name> --port "
                + Sessions.DefaultPort.ToString(CultureInfo.InvariantCulture) + ", or for a built game <game> --server -- --server <name> --port " + Sessions.DefaultPort.ToString(CultureInfo.InvariantCulture);
            if (unknown.Count != 0) text += ". Nobody knows " + string.Join(", ", unknown) + ": it is misspelled, or its module is not in this game (a game names its own options in ServerSettings.GameOptions)";
            return text;
        }

        // an option written with its value keeps the value out of the log
        private static string Shown(string option) => option.IndexOf('=') is var at and > 0 ? string.Concat(option.AsSpan(0, at), "=...") : option;

        /// <summary>A dedicated server's command line: --server &lt;name&gt; [--port &lt;n&gt;] and the options of chapter 29, the settings of the module whose options it holds; null when it names no server.</summary>
        public static ServerSettings? FromArguments(string[]? args = null)
        {
            args ??= Application.CommandLineArgs;
            string? name = SessionBootstrap.Arg(args, "--server");
            ServerSettings? s = null;
            var unknown = new List<string>();
            foreach (ServerOptions parser in Parsers)
            {
                if (parser.Read(args) is not { } read) continue;
                // two games of this process that brought one module: the newest copy reads the line for its own
                if (s == null || (read.Provider != null && read.Provider == s.Provider)) s = read;
                else unknown.Add("the options of both " + s.Provider + " and " + read.Provider);
            }
            for (int i = Array.IndexOf(args, "--") + 1; i < args.Length; i++)
                if (args[i].StartsWith("--", StringComparison.Ordinal) && !Known.Contains(args[i]) && !GameOptions.Contains(args[i]) && !Parsers.Exists(p => p.Names.Contains(args[i]))) unknown.Add(Shown(args[i]));
            // the player's own --server stands before the game's words
            if (name == null && Array.IndexOf(args, "--") >= 0 && SessionBootstrap.Flag(args, "--server"))
            {
                s ??= new ServerSettings();
                name = "server";
                s.Refuse("--server needs a name");
            }
            if (name == null && string.IsNullOrEmpty(s?.Name))
            {
                // a window, a joining client or thin clients are no server; without a -- the words are the player's own
                if (Array.IndexOf(args, "--") < 0) unknown.Clear();
                if ((Application.IsServer || (Application.IsBatchMode && unknown.Count != 0)) && !SessionBootstrap.Flag(args, "--connect") && !SessionBootstrap.Flag(args, "--thin-clients")) Log.Warning("net", Unnamed(unknown));
                return null;
            }
            s ??= new ServerSettings();
            if (name != null) s.Name = name;
            s.UnknownOptions = unknown;
            s.Number(args, "--port", ref s.Port);
            s.MaxClients = Limit(args, "--max-clients");
            s.BandwidthKbps = Limit(args, "--bandwidth-kbps");
            s.CommandRate = Limit(args, "--command-rate");
            s.UnreliableRate = Limit(args, "--unreliable-rate");
            s.ReliableRate = Limit(args, "--reliable-rate");
            s.ReliableBurst = Limit(args, "--reliable-burst");
            s.MaxEventsPerTick = Limit(args, "--max-events-per-tick");
            s.AwaySeconds = Limit(args, "--away-seconds");
            for (int i = Array.IndexOf(args, "--") + 1; i < args.Length; i++)
                if (args[i] == "--public") s.PublicAddresses.Add(i + 1 < args.Length ? args[i + 1] : "");
            s.Text(args, "--lan", ref s.Lan);
            // a refused code is not repeated: the refusal goes to the log
            if (SessionBootstrap.Flag(args, "--join-code"))
            {
                if (SessionBootstrap.Arg(args, "--join-code") is { Length: 6 } digits && uint.TryParse(digits, NumberStyles.None, CultureInfo.InvariantCulture, out uint code) && code >= 100000) s.JoinCode = code;
                else s.Refuse("--join-code takes six digits that do not begin with 0");
            }
            s.Number(args, "--discovery-port", ref s.DiscoveryPort, zero: false);
            // a web port that is no number refuses the server instead of leaving its pages outside
            ushort? WebPort(string option)
            {
                if (!SessionBootstrap.Flag(args, option)) return null;
                if (ushort.TryParse(SessionBootstrap.Arg(args, option), NumberStyles.Integer, CultureInfo.InvariantCulture, out ushort web)) return web;
                unknown.Add(option + " without a port");
                return null;
            }
            s.WebSocketPort = WebPort("--websocket");
            s.WebTransportPort = WebPort("--webtransport");
            string? bind = s.WebSocketBind;
            s.Text(args, "--websocket-bind", ref bind);
            s.WebSocketBind = bind ?? s.WebSocketBind;
            for (int i = Array.IndexOf(args, "--") + 1; i < args.Length; i++)
                (args[i] switch { "--web-host" => s.WebHosts, "--web-origin" => s.WebOrigins, "--web-proxy" => s.WebProxies, _ => null })?.Add(i + 1 < args.Length ? args[i + 1] : "");
            s.Text(args, "--cert", ref s.WebCertificate);
            s.Text(args, "--cert-key", ref s.WebCertificateKey);
            s.Text(args, "--origin", ref s.Origin);
            s.Text(args, "--project", ref s.Project);
            s.Text(args, "--world", ref s.World);
            s.Text(args, "--content", ref s.Content);
            for (int i = Array.IndexOf(args, "--") + 1; i < args.Length - 1; i++)
                if (args[i] == "--warm" && !args[i + 1].StartsWith("--", StringComparison.Ordinal)) s.Warm.Add(args[i + 1]);
            if (SessionBootstrap.Flag(args, "--spawn"))
            {
                if ((SessionBootstrap.Arg(args, "--spawn") ?? "").Split(',') is { Length: 3 } xyz && Coordinate(xyz[0], out float sx) && Coordinate(xyz[1], out float sy) && Coordinate(xyz[2], out float sz)) s.Spawn = new Vec3(sx, sy, sz);
                else s.Refuse("--spawn takes x,y,z");
            }
            s.Text(args, "--authority", ref s.AuthorityFile);
            s.Number(args, "--kill-y", ref s.KillY);
            if (SessionBootstrap.Flag(args, "--drain-notice"))
                s.DrainNotice = double.TryParse(SessionBootstrap.Arg(args, "--drain-notice"), NumberStyles.Float, CultureInfo.InvariantCulture, out double notice) ? notice : -1;
            s.Number(args, "--linger", ref s.Linger);
            s.Number(args, "--arrival-wait", ref s.ArrivalWait, zero: false);
            if (SessionBootstrap.Flag(args, "--no-release-gate")) s.ReleaseGate = false;
            s.Number(args, "--release-wait", ref s.ReleaseWait, zero: false);
            s.Number(args, "--content-retry", ref s.ContentRetry, zero: false);
            s.Number(args, "--held-events", ref s.HeldEvents, zero: false);
            s.Number(args, "--held-bytes", ref s.HeldBytes, zero: false);
            s.Number(args, "--admission-events", ref s.AdmissionEvents, zero: false);
            return s;
        }
    }

    /// <summary>A player's connect token for an endpoint: true with the ticket, or with none when the player joins without; false with the reason ends the join.</summary>
    public delegate bool TicketRequest(string endpoint, out string? ticket, out string? why);

    public static unsafe class Sessions
    {
        public const ushort DefaultPort = 7800;

        /// <summary>A server world becomes a hosted one and listens on UDP: the port it got, 0 when refused.</summary>
        public static ushort Host(World server, ServerSettings settings) => HostOn(server, settings, false);

        /// <summary>Start admission on a named loopback listener. A relay can serve remote members on the same world.</summary>
        public static bool HostLocal(World server, ServerSettings settings) => HostOn(server, settings, true) != 0;

        private static ushort HostOn(World server, ServerSettings settings, bool local)
        {
            if (!Engine.Attached) return 0;
            string? problem = settings.UnknownOptions.Count == 0 ? settings.RefusedValue ?? settings.Problem()
                : "nobody knows " + string.Join(", ", settings.UnknownOptions) + " (a game names its own options in ServerSettings.GameOptions)";
            if (problem != null)
            {
                Log.Error("net", "the server world " + settings.Name + " is not hosted: " + problem);
                return 0;
            }
            if (!double.IsFinite(settings.DrainNotice) || settings.DrainNotice < 0)
            {
                Log.Error("net", "DrainNotice takes non-negative seconds");
                return 0;
            }
            if (settings.Lan == null ? settings.JoinCode != 0 || settings.DiscoveryPort != 0 : local)
            {
                Log.Error("net", "the server world " + settings.Name + " is not hosted: " + (local ? "Lan needs Sessions.Host, which listens in the network" : "JoinCode and DiscoveryPort belong to Lan, the name of the game in the local network"));
                return 0;
            }
            string hosting = Settings(settings);
            if (!Asked(null, hosting, out string refused))
            {
                Log.Error("net", "the server world " + settings.Name + " is not hosted: " + refused);
                return 0;
            }
            string options = PersistAbi.Json(w =>
            {
                w.WriteNumber("max_clients", settings.MaxClients);
                w.WriteNumber("bandwidth_kbps", settings.BandwidthKbps);
                w.WriteNumber("command_rate", settings.CommandRate);
                w.WriteNumber("unreliable_rate", settings.UnreliableRate);
                w.WriteNumber("reliable_rate", settings.ReliableRate);
                w.WriteNumber("reliable_burst", settings.ReliableBurst);
                w.WriteNumber("max_events_per_tick", settings.MaxEventsPerTick);
                w.WriteNumber("away_seconds", settings.AwaySeconds);
                w.WriteStartArray("public_addresses");
                foreach (string address in settings.PublicAddresses) w.WriteStringValue(address);
                w.WriteEndArray();
                if (settings.Lan is { } lan)
                {
                    w.WriteStartObject("lan");
                    w.WriteString("name", lan);
                    w.WriteNumber("join_code", settings.JoinCode);
                    w.WriteNumber("discovery_port", settings.DiscoveryPort);
                    w.WriteEndObject();
                }
                if (local || (settings.WebSocketPort == null && settings.WebTransportPort == null)) return;
                w.WriteStartObject("web");
                if (settings.WebSocketPort is { } ws) w.WriteNumber("websocket", ws);
                if (settings.WebTransportPort is { } wt) w.WriteNumber("webtransport", wt);
                w.WriteString("websocket_bind", settings.WebSocketBind);
                foreach (var (key, names) in new[] { ("hosts", settings.WebHosts), ("origins", settings.WebOrigins), ("proxies", settings.WebProxies) })
                {
                    w.WriteStartArray(key);
                    foreach (string name in names) w.WriteStringValue(name);
                    w.WriteEndArray();
                }
                if (settings.WebCertificate != null) w.WriteString("certificate", settings.WebCertificate);
                if (settings.WebCertificateKey != null) w.WriteString("certificate_key", settings.WebCertificateKey);
                w.WriteEndObject();
            });
            using (var json = new Utf8(options, stackalloc byte[256]))
                if (Engine.Api->net_server_options(server.Checked, json.Ptr, json.Length) == 0) return 0;
            using (var n = new Utf8(settings.Name ?? "", stackalloc byte[128]))
                if (Engine.Api->net_host(server.Checked, n.Ptr, n.Length) == 0) return 0;
            ushort port = NetWorlds.Listen(server, local ? "loopback:" + settings.Name : "udp://0.0.0.0:" + settings.Port.ToString(CultureInfo.InvariantCulture));
            // the open server or the provider the settings name (chapter 33, "Hosted server")
            if (port != 0 && !Asked(server, hosting, out string why))
            {
                Log.Error("net", "the server world " + settings.Name + " is not hosted: " + why);
                return 0;
            }
            if (port != 0) lock (HostedSettings)
            {
                HostedSettings[settings.Name ?? ""] = settings;
                HostedNames[(ulong)server.Handle] = settings.Name ?? "";
                if (settings.Save != null) HostedWorlds[(ulong)server.Handle] = new WorldCaptures(settings.Save);
                else HostedWorlds.Remove((ulong)server.Handle);
            }
            return port;
        }

        // The settings by their names in the engine: only what the game set, so a setting the server does not know is refused by name.
        private static string Settings(ServerSettings s) => PersistAbi.Json(w =>
            {
                w.WriteString("name", s.Name ?? "server");
                if (!string.IsNullOrEmpty(s.Provider)) w.WriteString("provider", s.Provider);
                if (s.Save != null) w.WriteNumber("save", s.Save.Handle);
                if (!string.IsNullOrEmpty(s.Origin)) w.WriteString("origin", s.Origin);
                if (!string.IsNullOrEmpty(s.Project)) w.WriteString("project", s.Project);
                if (s.Authority != null) w.WriteString("authority", s.Authority);
                if (s.AuthorityFile != null) w.WriteString("authority_file", s.AuthorityFile);
                if (!string.IsNullOrEmpty(s.Content)) w.WriteString("content", s.Content);
                if (s.Spawn is { } spawn)
                {
                    w.WriteStartArray("spawn");
                    foreach (float at in new[] { spawn.x, spawn.y, spawn.z })
                        if (float.IsFinite(at)) w.WriteNumberValue(at);
                        else w.WriteStringValue(at.ToString(CultureInfo.InvariantCulture));
                    w.WriteEndArray();
                }
                w.WriteNumber("drain_notice", s.DrainNotice);
                if (s.Linger != 0) ServerSettings.WriteNumber(w, "linger", s.Linger);
                if (s.ArrivalWait != 0) ServerSettings.WriteNumber(w, "arrival_wait_seconds", s.ArrivalWait);
                if (!s.ReleaseGate) w.WriteBoolean("release_gate", false);
                if (s.ReleaseWait != 0) ServerSettings.WriteNumber(w, "release_wait_seconds", s.ReleaseWait);
                if (s.ContentRetry != 0) ServerSettings.WriteNumber(w, "content_retry_seconds", s.ContentRetry);
                if (s.HeldEvents != 0) w.WriteNumber("held_events", s.HeldEvents);
                if (s.HeldBytes != 0) w.WriteNumber("held_bytes", s.HeldBytes);
                if (s.AdmissionEvents != 0) w.WriteNumber("admission_events", s.AdmissionEvents);
                if (!float.IsNaN(s.KillY)) ServerSettings.WriteNumber(w, "kill_y", s.KillY);
                if (!string.IsNullOrEmpty(s.World)) w.WriteString("world", s.World);
                w.WriteStartArray("warm");
                foreach (string c in s.Warm) w.WriteStringValue(c);
                w.WriteEndArray();
                s.Write(w);
            });

        // the engine's answer to the settings: without a world whether they can be hosted, asked before the server listens
        private static bool Asked(World? server, string json, out string why)
        {
            using var answer = System.Text.Json.JsonDocument.Parse(ModuleServices.Request(server, "hosting", json));
            why = answer.RootElement.TryGetProperty("error", out var error) ? error.GetString() ?? "" : "";
            return answer.RootElement.TryGetProperty("ok", out var ok) && ok.GetBoolean();
        }

        // A destroyed world's hosted settings go with it (NetWorlds.Destroy): its backend and credential stay in no table.
        internal static void Forget(World world)
        {
            lock (HostedSettings)
            {
                if (HostedNames.Remove((ulong)world.Handle, out var name)) HostedSettings.Remove(name);
                HostedWorlds.Remove((ulong)world.Handle);
            }
        }

        /// <summary>Where Join gets the connect token of a player it was given none for; a game's login or a module's account client sets it.</summary>
        public static TicketRequest? TicketSource;

        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            TicketSource = GameHandlers.Drop(TicketSource, owner);
        }

        /// <summary>Joins as a player; without a ticket it asks TicketSource for one. A wss:// or https:// endpoint joins over a web session, as a page has to; with a ticket every other endpoint is UDP to the ticket's own addresses. Called from a main-thread system of the joining world, the join system attaches at the end of that step (the world's safe point) so the world keeps stepping; a call that cannot be deferred (a parallel chunk system or another thread while stepping) is refused with an error.</summary>
        public static bool Join(World client, string endpoint, string? ticket = null) => Join(client, endpoint, ticket, null);

        /// <summary>Join over UDP behind the network simulator (manual 25), whatever the endpoint names, each way with its profile; seed drives both ways. A zone switch keeps it, NetWorlds.SetSimulatedLink changes it and SimulatedLinkStatistics counts. Without a ticket the server is one of this process.</summary>
        public static bool Join(World client, string endpoint, string? ticket, SimProfile outgoing, SimProfile incoming, ulong seed) => Join(client, endpoint, ticket, (outgoing, incoming, seed));

        private static bool Join(World client, string endpoint, string? ticket, (SimProfile Outgoing, SimProfile Incoming, ulong Seed)? line)
        {
            if (!Engine.Attached || Engine.Api->net_join(client.Checked) == 0) return false;
            if (string.IsNullOrEmpty(ticket) && TicketSource is { } source && !source(endpoint, out ticket, out string? why))
            {
                Log.Error("net", "join: " + (string.IsNullOrEmpty(why) ? "the ticket source has no connect token" : why));
                return false;
            }
            if (string.IsNullOrEmpty(ticket)) return line is { } l ? NetWorlds.Connect(client, endpoint, l.Outgoing, l.Incoming, l.Seed) : NetWorlds.Connect(client, endpoint);
            byte[] token;
            try { token = Convert.FromBase64String(ticket); }
            catch (FormatException) { Log.Error("net", "join: the ticket is no base64 connect token"); return false; }
            return line is { } s ? NetWorlds.Connect(client, token, s.Outgoing, s.Incoming, s.Seed) : NetWorlds.Connect(client, endpoint, token);
        }

        /// <summary>The six digits that let a player into a server world hosted with ServerSettings.Lan, 0 for any other world. The host may replace them while it runs, so a lobby reads them again for every frame it shows them and keeps no copy.</summary>
        public static uint JoinCode(World server) => Engine.Attached ? Engine.Api->net_lan_join_code(server.Checked) : 0;

        /// <summary>Looks for the games of the local network that a server world with ServerSettings.Lan hosts and answers at once; the search runs in the background for the milliseconds given, at most 60000, and its games come in while it does. Zero selects port 47800, as DiscoveryPort does.</summary>
        public static LanSearch FindLan(ushort discoveryPort = 0, int milliseconds = 1500) =>
            new(Engine.Attached ? Engine.Api->net_lan_search(discoveryPort, (uint)Math.Max(0, milliseconds)) : 0);

        /// <summary>Joins a game of the local network with the six digits its host shows. The host is asked in the background, then the connection stands as after every Join; LanJoin tells how far it is and why it ended. False when the client cannot join now, the reason in the log.</summary>
        public static bool Join(World client, LanGame game, uint joinCode)
        {
            ArgumentNullException.ThrowIfNull(game);
            if (!Engine.Attached || Engine.Api->net_join(client.Checked) == 0) return false;
            using var address = new Utf8(game.Address, stackalloc byte[64]);
            return Engine.Api->net_lan_join(client.Checked, address.Ptr, address.Length, joinCode) != 0;
        }

        /// <summary>How the client's last Join of a LanGame stands: None before one and after any other connect or a disconnect.</summary>
        public static LanJoinState LanJoin(World client) => Engine.Attached ? (LanJoinState)Engine.Api->net_lan_join_state(client.Checked) : LanJoinState.None;

        /// <summary>A connect token (base64, as Join takes it) for a udp://host:port with the claims, valid 1 to 3600 s, sealed with this process's JAGE_TOKEN_KEY under JAGE_TOKEN_KEY_ID (1 when unset); null when refused, the reason in the log. A shipped client never holds the key: it refuses there.</summary>
        public static string? IssueTicket(string endpoint, NetTicket claims, uint expireSeconds = 300) => Issue(endpoint, claims, expireSeconds, null, 0);

        /// <summary>The same sealed with a 32-byte key the caller holds (a login service's secret store, a key rotation) under its key id, 0 to 254. A shipped client never holds a token key.</summary>
        public static string? IssueTicket(string endpoint, NetTicket claims, ReadOnlySpan<byte> key, byte keyId, uint expireSeconds = 300)
        {
            if (key.Length != 32) { Log.Error("net", "IssueTicket: the token key is 32 bytes, not " + key.Length.ToString(CultureInfo.InvariantCulture)); return null; }
            fixed (byte* k = key) return Issue(endpoint, claims, expireSeconds, k, keyId);
        }

        static string? Issue(string endpoint, NetTicket claims, uint expireSeconds, byte* key, uint keyId)
        {
            if (!Engine.Attached) { Log.Error("net", "IssueTicket: no engine is attached"); return null; }
            // a shipped windowed client: not a development run, no server, not headless, not the editor
            if (key == null && !Application.IsDebugBuild && !Application.IsServer && !Application.IsBatchMode && !Application.IsEditor)
            {
                Log.Error("net", "IssueTicket: a shipped client holds no token key and issues no tickets; join with a ticket your service issued, or issue it in a server's process (--server) or a login service's, which runs with --batch-mode or JAGE_BATCH=1");
                return null;
            }
            ulong* c = stackalloc ulong[3] { claims.account, claims.character, claims.flags };
            byte* token = stackalloc byte[1024];
            using var e = new Utf8(endpoint, stackalloc byte[128]);
            if (Engine.Api->net_issue_token(e.Ptr, e.Length, c, expireSeconds, key, keyId, token, 1024) == 0) return null;
            string ticket = Convert.ToBase64String(new ReadOnlySpan<byte>(token, 1024));
            new Span<byte>(token, 1024).Clear();
            return ticket;
        }

        /// <summary>A server refuses or closes a connection with a game-defined code at its next receive.</summary>
        public static void Disconnect(World server, Entity connection, ushort gameCode = 0)
        {
            if (!server.IsServer()) return;
            if (!server.Has<NetDisconnectRequest>(connection)) server.Add<NetDisconnectRequest>(connection);
            server.Set(connection, new NetDisconnectRequest { game_code = gameCode });
        }

        /// <summary>Adds the state of the open server's streamed world to a batch for ServerSettings.Save, beside the game's own writes: one commit holds both (chapter 33, "Hosted server").
        /// What a refused commit or a dropped batch held is in the next capture again. Call it on the main thread; the commit may run on another one.</summary>
        public static bool CaptureWorld(World server, KeyValueBatch batch)
        {
            ArgumentNullException.ThrowIfNull(batch);
            void* data = null;
            ulong number = 0;
            WorldCaptures? world;
            lock (HostedSettings) HostedWorlds.TryGetValue((ulong)server.Checked, out world);
            ulong size = Engine.Api->session_capture_world(server.Checked, world?.Stored ?? 0, &data, &number);
            byte[] bytes = NativeData.Take<byte>(data, size);
            if (number == 0 || world == null) return false;
            batch.Capture(world, number);
            for (int at = 0; at < bytes.Length;)
            {
                uint kind = BitConverter.ToUInt32(bytes, at);
                int key = checked((int)BitConverter.ToUInt32(bytes, at + 4)), value = checked((int)BitConverter.ToUInt32(bytes, at + 8));
                at += 12;
                string name = System.Text.Encoding.UTF8.GetString(bytes, at, key);
                bool set = kind == Abi.JAGE_KV_SET;
                batch.Captured(world, set, name, set ? System.Text.Encoding.UTF8.GetString(bytes, at + key, value) : "");
                at += key + value;
            }
            return true;
        }

        /// <summary>Asks for the ground at the position a login will stand at, as its Transform will hold it: true when it is loaded, so its body may be spawned in this step.
        /// Else its NetAdmission is gone: it comes back once the ground is loaded, or the login was refused, for one because the position is not finite (chapter 33, "Hosted server").</summary>
        public static bool HoldAdmission(World server, Entity connection, Vec3 position)
        {
            float* p = stackalloc float[3] { position.x, position.y, position.z };
            return Engine.Api->session_hold_admission(server.Checked, connection.Id, p) != 0;
        }

        /// <summary>Starts a content patch from an origin, empty: ServerSettings.Origin (chapter 33, "Hosted server"). False when none starts, for one because the last is still running;
        /// the log says how it ends, and every client is told the new release.</summary>
        public static bool Patch(World server, string origin = "")
        {
            using var o = new Utf8(origin, stackalloc byte[512]);
            return Engine.Api->session_patch(server.Checked, o.Ptr, o.Length) != 0;
        }

        /// <summary>The game is ready for the server's end that ZoneDrainNotice announced; false without a notice.</summary>
        public static bool DrainReady(World server)
        {
            if (!server.TryGetSingletonEntity<ZoneDrainNotice>(out Entity notice)) return false;
            server.Destroy(notice);
            return true;
        }

        /// <summary>Welcomed, in game and not lost: false once the transport reports the server gone (its silence timeout, 10 s by default); a switch of servers stays joined.</summary>
        public static bool IsJoined(World client)
        {
            using var q = client.Query().With<NetConnection>().With<NetInGame>().Build();
            using var found = q.CollectEntities(Jage.Collections.Allocator.Temp);
            for (int i = 0; i < found.Length; ++i)
                if (client.Read<NetConnection>(found[i]).state != NetLinkState.Disconnected) return true;
            return false;
        }

        // The settings each hosted server world was hosted with, by its name: kept here, never in a world's state.
        private static readonly Dictionary<string, ServerSettings> HostedSettings = new(StringComparer.Ordinal);
        private static readonly Dictionary<ulong, string> HostedNames = new();
        private static readonly Dictionary<ulong, WorldCaptures> HostedWorlds = new();

        /// <summary>The settings the server world of that name was hosted with, null when no such world runs in this process: a module reads its own fields from them.</summary>
        public static ServerSettings? HostedWith(string name)
        {
            lock (HostedSettings) return HostedSettings.TryGetValue(name, out var settings) ? settings : null;
        }
    }

    /// <summary>Process roles from the command line: --server, --thin-clients, a shipped client, else the host's world (chapter 29).</summary>
    public class SessionBootstrap : NetBootstrap
    {
        public override bool Initialize(string defaultWorldName)
        {
            NetWorlds.AutoConnectPort = 0;
            if (Arg("--thin-clients") is { } thin && int.TryParse(thin, NumberStyles.Integer, CultureInfo.InvariantCulture, out int count))
            {
                string endpoint = Arg("--connect") ?? "udp://127.0.0.1:" + Sessions.DefaultPort.ToString(CultureInfo.InvariantCulture);
                CreateThinClientFleet(count, endpoint);
                Log.Info("net", "created " + count.ToString(CultureInfo.InvariantCulture) + " thin clients joining " + endpoint);
                return true;
            }
            if (ServerSettings.FromArguments() is { } server)
            {
                ServerSettings.Next = server;
                if (!CreateServerWorld(server.Name).IsValid)
                {
                    // never a process that runs on without its server
                    Application.Quit(1);
                    throw new InvalidOperationException("the server world " + server.Name + " is not hosted, the log says why");
                }
                return true;
            }
            // a dedicated server's line without a name makes no player of it: FromArguments said what is missing
            if (!Application.IsBatchMode && !Application.IsEditor && (!Application.IsServer || Flag("--connect")))
            {
                OnBeforeClientWorld();
                CreateClientWorld("Client");
            }
            return true;
        }

        /// <summary>The load-test fleet; a game overrides it to give each thin client its ticket.</summary>
        protected virtual void CreateThinClientFleet(int count, string endpoint)
        {
            for (int i = 0; i < count; i++) Sessions.Join(CreateThinClientWorld("Thin Client " + i.ToString(CultureInfo.InvariantCulture)), endpoint);
        }

        /// <summary>A shipped player, just before its client world: the game arms its login.</summary>
        protected virtual void OnBeforeClientWorld() { }

        /// <summary>A game flag: one of the game's words, those after the player's "--" (all words without one).</summary>
        public static bool Flag(string name) => Flag(Application.CommandLineArgs, name);
        public static bool Flag(string[] args, string name)
        {
            for (int i = Array.IndexOf(args, "--") + 1; i < args.Length; i++)
                if (args[i] == name) return true;
            return false;
        }

        /// <summary>The value of a game option: its words follow the player's "--" (all words without one); a "--" word is never a value.</summary>
        public static string? Arg(string name) => Arg(Application.CommandLineArgs, name);
        public static string? Arg(string[] args, string name)
        {
            for (int i = Array.IndexOf(args, "--") + 1; i < args.Length - 1; i++)
                if (args[i] == name && !args[i + 1].StartsWith("--", StringComparison.Ordinal)) return args[i + 1];
            return null;
        }
    }
}

namespace Jage.Components
{
    public partial struct NetServerInfo
    {
        public readonly string Name => EngineMemory.Text(name) ?? "";
    }

    public partial struct NetActor
    {
        /// <summary>the identity's text: the server's, and a client's from the snapshot that brought the ghost</summary>
        public readonly string Id => EngineMemory.Text(id) ?? "";
        public static StringId Named(string id) => EngineMemory.Intern(id);
    }

    public partial struct NetTicket
    {
        public readonly bool IsEmpty => account == 0 && character == 0 && flags == 0;
        public const uint GameMasterFlag = 1u;
        public readonly bool GameMaster => (flags & GameMasterFlag) != 0;
    }
}
