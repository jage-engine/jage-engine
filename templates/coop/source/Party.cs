using System;
using System.Collections.Generic;
using System.Globalization;
using System.Net;
using System.Net.Sockets;
using System.Text;
using Jage;
using Jage.Audio;
using Jage.Collections;
using Jage.Components;
using Jage.Framework;
using Jage.Input;
#if JAGE_STEAM
using Jage.Steam;
#endif

namespace __NAME__
{
    // A party: the framework's lobby screens, the worlds it plays in, whether the round runs, and whether this player owns it.
    public interface IParty : IDisposable
    {
        LobbyMenus Menus { get; }
        World Server { get; }
        World Client { get; }
        bool Playing { get; }
        bool Owner { get; }
        bool Open();
        void Pump(float seconds);
        // the owner's: the round stops and everyone returns to the room together
        void Back();
        void Leave();
    }

    // Runs the party in the host world from the first frame: Steam's invitations arrive in the main menu, the menus close once the round starts.
    public sealed class PartySystem : ISystem
    {
        public static IParty? Current { get; private set; }
        static bool playing;
        static World closing;
        static float closingFor;

        public void Declare(SystemBuilder b) => b.Name("__NAME__.party").Doc("pumps the party and switches between the menus and the round").Group(SystemGroup.Presentation);

        public void OnStart(World world)
        {
#if JAGE_STEAM
            if (!SessionBootstrap.Flag("--lan") && Start(SteamRelay.Open(Coop.SteamApp), Application.CommandLineArgs)) return;
#endif
            if (SessionBootstrap.Flag("--host") || SessionBootstrap.Arg("--join") != null) Begin();
        }

#if JAGE_STEAM
        // The Steam party listens from the first frame, so an invitation accepted in the main menu joins.
        public static bool Start(SteamRelay? relay, string[] args)
        {
            if (relay == null) return false;
            Current = new SteamCoop(relay);
            if (SteamRelay.LaunchLobby(args) != 0) Current.Open();
            return true;
        }
#endif

        public void OnUpdate(ref SystemContext ctx)
        {
            if (closing.IsLiveClient() && (!Sessions.IsJoined(closing) || (closingFor += ctx.DeltaTime) > 2.5f)) Closed();
            if (Current == null) return;
            Current.Pump(ctx.DeltaTime);
            if (Current.Playing != playing) Turn();
        }

        public void OnDestroy()
        {
            Current?.Dispose();
            Current = null;
            if (closing.IsLiveClient()) Closed();
        }

        // A client that leaves closes its connection and lives until the close went out, so the server frees its seat and what it held at once.
        public static void Close(World client)
        {
            if (closing.IsLiveClient()) Closed();
            NetWorlds.Disconnect(client);
            closing = client;
            closingFor = 0f;
        }

        static void Closed()
        {
            NetWorlds.Destroy(closing);
            closing = default;
        }

        // The main menu's Play together: the Steam party when the jage-steam package is in the project and Steam runs, else the LAN party.
        public static void Begin()
        {
            Current ??= Create();
            Current.Open();
            if (Current is LanParty lan) lan.Arguments();
        }

        // The pause menu's Back to the lobby, for the owner.
        public static void BackToLobby() => Current?.Back();

        // The pause menu's Leave: the LAN party ends, the Steam party leaves its lobby and keeps listening for invitations.
        public static void End()
        {
            Current?.Leave();
            if (Current is LanParty)
            {
                Current.Dispose();
                Current = null;
            }
            playing = false;
            Cursor.LockState = CursorLockMode.None;
            Jage.Framework.Menus.Clear();
            Jage.Framework.Menus.Push<MainMenu>();
        }

        static IParty Create()
        {
            var lan = new LanParty();
#if JAGE_STEAM
            Log.Info("__NAME__", "Steam is not running or refused the app: the party plays over the local network");
            lan.Menus.Status("steam");
#endif
            return lan;
        }

        // The round started: no menu; it ended or the server went: the main menu with the lobby over it.
        void Turn()
        {
            playing = Current!.Playing;
            Jage.Framework.Menus.Clear();
            if (!playing)
            {
                Jage.Framework.Menus.Push<MainMenu>();
                Current.Open();
            }
            Cursor.LockState = playing ? CursorLockMode.Locked : CursorLockMode.None;
        }
    }

    // A world that was destroyed has no role; asking one throws.
    static class PartyWorlds
    {
        public static bool IsLiveClient(this World world) => world.IsValid && world.IsClient();
        public static bool IsLiveServer(this World world) => world.IsValid && world.IsServer();
    }

    // The name this player typed once: kept with the game's settings, changed in the options. The computer's account name is read nowhere.
    public static class PlayerName
    {
        static TextSetting? row;

        public static void Declare() => _ = Typed;

        // the row of the running game: a game that starts again in one program has let go of the last one
        static TextSetting Typed
        {
            get
            {
                if (row is not { Valid: true }) row = Settings.Text("player.name");
                if (!row.Valid) row = Settings.Text("player.name", "", Coop.NameLength);
                return row;
            }
        }

        // What the others see, --name before the setting; empty while none was typed, then the server names this player by its seat.
        public static string Shown => Fit(SessionBootstrap.Arg("--name") ?? Typed.Value ?? "");

        public static void Keep(string text)
        {
            Typed.Set(Fit(text));
            Settings.Save();
        }

        // the game's rule for a name, as its message has it
        static string Fit(string text)
        {
            string name = Coop.CleanName(text, 0);
            while (Encoding.UTF8.GetByteCount(name) > FixedString32Bytes.MaxBytes) name = name.Substring(0, name.Length - 1).TrimEnd();
            return name;
        }
    }

    // The party without Steam, in the local network (JAGE manual, chapter 29, "Play in the local network"): a host with a name and a join code, a search for hosts, a join by code.
    public sealed class LanParty : IParty
    {
        public LobbyMenus Menus { get; } = new() { Codes = true };
        public World Server { get; private set; }
        public World Client { get; private set; }
        public bool Playing { get; private set; }
        public bool Owner => Client.IsLiveClient() && Client.TryGetSingleton<Round>(out var r) && r.owner != 0 && r.owner == Self();
        readonly List<LobbyMember> members = new();
        static readonly Comparison<LobbyMember> ById = (a, b) => a.Id.CompareTo(b.Id);
        LanSearch? search;
        IReadOnlyList<LanGame> games = System.Array.Empty<LanGame>();
        bool hello, joined, asks, shown, named;
        float waiting;
        ulong room;
        uint shownCode;
        readonly ushort wanted;
        ushort discovery;
        static readonly byte[] Nothing = new byte[1];
        Socket? reach;
        bool blocked;
        float asked;
        // Where a host asks whether the system lets this game into the local network; a test names a place it is refused.
        public IPEndPoint Reach { get; set; } = new(IPAddress.Broadcast, 9);

        // discoveryPort: where hosts answer searches, 0 for --discovery-port or the engine's own.
        public LanParty(ushort discoveryPort = 0)
        {
            wanted = discoveryPort != 0 ? discoveryPort : Port("--discovery-port", LanGame.DefaultDiscoveryPort);
            Menus.Action = Handle;
        }

        // What the others see in their list: the host's name, or the game's while the host has none.
        public static string GameName() => PlayerName.Shown is { Length: > 0 } name
            ? LocalizationManager.Current.Localize("jage.lobby.game").Replace("{name}", name, StringComparison.Ordinal) : "__TITLE__";

        public bool Open() => Menus.Open();

        // The command line: -- --host hosts at once, -- --join <address> --join-code <six digits> joins at once.
        public void Arguments()
        {
            if (Client.IsLiveClient()) return;
            if (SessionBootstrap.Flag("--host")) Host();
            else if (SessionBootstrap.Arg("--join") is { } address)
            {
                Menus.Address = address;
                Menus.Code = SessionBootstrap.Arg("--join-code") ?? "";
                Join(0);
            }
        }

        void Handle(LobbyAction action, ulong id)
        {
            switch (action)
            {
                case LobbyAction.Host: Named(() => Host()); break;
                case LobbyAction.Find: Find(); break;
                case LobbyAction.Join: Named(() => Join(id)); break;
                case LobbyAction.Invite: Menus.Status(!Server.IsLiveServer() ? "invite.guest" : blocked ? "blocked" : discovery == wanted ? "invite.lan" : "unlisted"); break;
                case LobbyAction.Ready: Send(new ReadyChange { ready = !LocalReady() }); break;
                case LobbyAction.Start: Send(new RoundOrder { action = Coop.StartRound }); break;
                case LobbyAction.Leave: Leave(); break;
            }
        }

        // A player without a name is asked before he hosts or joins; a second try goes on, and after a game he is asked again.
        void Named(Action go)
        {
            if (!named && PlayerName.Shown.Length == 0 && Jage.Framework.Menus.IsOpen && Jage.Framework.Menus.Push<NameMenu>(go)) named = true;
            else go();
        }

        public bool Host()
        {
            Stop();
            Server = NetWorlds.CreateServer("coop");
            ushort port = Port("--port", Sessions.DefaultPort);
            if (!Free(port))
            {
                Log.Info("__NAME__", "UDP port " + port.ToString(CultureInfo.InvariantCulture) + " is in use: hosting on a free one");
                port = 0;
            }
            // a second host on this computer answers on a port of its own: a search does not find it, its address does
            discovery = Free(wanted) ? wanted : FreePort();
            var settings = new ServerSettings { Name = "coop", Port = port, MaxClients = Coop.Seats, Lan = GameName(), JoinCode = Digits(SessionBootstrap.Arg("--join-code")), DiscoveryPort = discovery };
            ushort bound = Server.IsLiveServer() ? Sessions.Host(Server, settings) : (ushort)0;
            if (bound == 0) { Stop(); Menus.Status("error"); return false; }
            Log.Info("__NAME__", "hosting on UDP port " + bound.ToString(CultureInfo.InvariantCulture) + ", searches are answered on " + discovery.ToString(CultureInfo.InvariantCulture));
            // this player is in the server's process and needs no code
            Client = NetWorlds.CreateClient("coop player");
            if (!Client.IsLiveClient() || !Sessions.Join(Client, "udp://127.0.0.1:" + bound.ToString(CultureInfo.InvariantCulture))) { Stop(); Menus.Status("error"); return false; }
            Menus.Status("pending");
            return true;
        }

        // The answers come in while the search runs: Pump shows them.
        public void Find()
        {
            if (asks) Stop();
            search?.Cancel();
            search = Sessions.FindLan(wanted);
            games = System.Array.Empty<LanGame>();
            Menus.Results(System.Array.Empty<LobbyResult>());
            Menus.Status("searching");
        }

        void Searched()
        {
            bool running = search!.Running;
            if (!ReferenceEquals(games, search.Games))
            {
                games = search.Games;
                var results = new LobbyResult[games.Count];
                for (int i = 0; i < results.Length; ++i) results[i] = new LobbyResult((ulong)(i + 1), games[i].Name, games[i].Players, games[i].MostPlayers);
                Menus.Results(results);
                Menus.Status("listed");
            }
            if (running) return;
            search = null;
            if (games.Count == 0) Menus.Status("empty.lan");
        }

        // The listed game of this id, or the address that was typed, with the six digits the host sees.
        public bool Join(ulong id)
        {
            if (asks) Stop();  // another join takes the place of the one that asks
            string typed = Menus.Address.Trim();
            LanGame? game = id > 0 && (int)id <= games.Count ? games[(int)id - 1] : LanGame.At(typed.Contains(':') ? typed : typed + ":" + wanted.ToString(CultureInfo.InvariantCulture));
            if (game == null) { Menus.Status("address.wrong"); return false; }
            uint code = Digits(Menus.Code);
            if (code == 0) { Menus.Status("code.missing"); return false; }
            Stop();
            Client = NetWorlds.CreateClient("coop player");
            if (!Client.IsLiveClient() || !Sessions.Join(Client, game, code)) { Stop(); Menus.Status("error"); return false; }
            asks = true;
            shown = Menus.Visible;
            Menus.Status("asking");
            return true;
        }

        public void Pump(float seconds)
        {
            if (search != null) Searched();
            if (!Client.IsLiveClient()) return;
            bool now = Sessions.IsJoined(Client);
            if (joined && !now) { Stop(); Menus.Left(); Menus.Status("lost.lan"); return; }
            if (!now)
            {
                if (GaveUp()) { Stop(); Menus.Status(""); return; }
                LanJoinState state = Sessions.LanJoin(Client);
                waiting += seconds;
                // 15 s at most for the host's answer, then 30 s: a host that still loads lets nobody into the room
                if (asks && state != LanJoinState.Asking) { asks = false; waiting = 0f; Menus.Status("pending"); }
                string? why = Why(state) ?? (waiting > (asks ? 15f : 30f) ? asks ? "silent" : "error" : null);
                if (why != null) { Stop(); Menus.Status(why); }
                return;
            }
            joined = true;
            named = false;
            if (!hello) hello = NetEvents.Send(Client, new Hello { name = PlayerName.Shown });
            Playing = Started();
            if (!Playing) Room();
            if (room != 0 && Server.IsLiveServer())
            {
                Invite();
                if (!Playing) Reached(seconds);
            }
        }

        // A host asks every two seconds: on a Mac the answer changes with the player's, without a network when it comes back.
        void Reached(float seconds)
        {
            if (OperatingSystem.IsIOS() || (reach != null && (asked += seconds) < 2f)) return;
            asked = 0f;
            bool refused = blocked;
            try
            {
                reach ??= new Socket(AddressFamily.InterNetwork, SocketType.Dgram, ProtocolType.Udp) { EnableBroadcast = true, Blocking = false };
                reach.SendTo(Nothing, Reach);
                refused = false;
            }
            catch (SocketException e) when (e.SocketErrorCode is not (SocketError.WouldBlock or SocketError.NoBufferSpaceAvailable))
            {
                if (!blocked) Log.Info("__NAME__", "the system lets this game send nothing into the local network: " + e.Message + " (error " + e.NativeErrorCode.ToString(CultureInfo.InvariantCulture) + ")");
                refused = true;
            }
            catch (SocketException) { }
            if (refused == blocked) return;
            blocked = refused;
            Menus.Status(blocked ? "blocked" : discovery != wanted ? "unlisted" : "");
        }

        // A player who goes back from the lobby before the host let him in no longer wants to join.
        bool GaveUp()
        {
            shown |= Menus.Visible;
            return shown && !Server.IsLiveServer() && !Menus.Visible && (!Jage.Framework.Menus.IsOpen || Jage.Framework.Menus.Current is MainMenu);
        }

        // The sentence of a join that ended (localization/menus), null while it is under way.
        static string? Why(LanJoinState state) => state switch
        {
            LanJoinState.WrongCode => "code.wrong",
            LanJoinState.NoAnswer => "silent",
            LanJoinState.OtherVersion => "version",
            LanJoinState.Full => "full",
            LanJoinState.Waits => "waits",
            LanJoinState.Refused or LanJoinState.Closed => "error",
            _ => null
        };

        // The host reads the code again and again: the server may replace it while it runs.
        void Invite()
        {
            uint code = Sessions.JoinCode(Server);
            if (code == shownCode) return;
            shownCode = code;
            string address = OwnAddress() + (discovery == LanGame.DefaultDiscoveryPort ? "" : ":" + discovery.ToString(CultureInfo.InvariantCulture));
            var words = LocalizationManager.Current;
            Menus.Invitation = GameName() + "\n" + words.Localize("jage.lobby.code") + ": " + code.ToString(CultureInfo.InvariantCulture) + "\n" + words.Localize("jage.lobby.address.own") + ": " + address;
            if (discovery != wanted && !blocked) Menus.Status("unlisted");
        }

        public void Back() { if (Playing && Owner) Send(new RoundOrder { action = Coop.BackToLobby }); }

        public void Leave()
        {
            Stop();
            Menus.Left();
        }

        void Stop()
        {
            if (Client.IsLiveClient())
            {
                VoiceChat.Stop(Client);
                if (Server.IsLiveServer()) NetWorlds.Destroy(Client);
                else PartySystem.Close(Client);
            }
            if (Server.IsLiveServer()) NetWorlds.Destroy(Server);
            Client = Server = default;
            Playing = hello = joined = asks = shown = false;
            waiting = 0f;
            room = 0;
            shownCode = 0;
            blocked = false;
            reach?.Dispose();
            reach = null;
            search?.Cancel();
            search = null;
        }

        public void Dispose() => Stop();

        bool Send<T>(in T value) where T : unmanaged, IEvent => Client.IsLiveClient() && NetEvents.Send(Client, value);

        bool Started() => Client.TryGetSingleton<Round>(out var r) && r.started;

        bool LocalReady()
        {
            using var q = Client.Query().With<CoopPlayer>().With<NetOwnedLocally>().Build();
            using var found = q.CollectEntities(Allocator.Temp);
            return found.Length > 0 && Client.Read<CoopPlayer>(found.AsSpan()[0]).ready;
        }

        int Self()
        {
            using var q = Client.Query().With<NetOwner>().With<NetOwnedLocally>().Build();
            using var found = q.CollectEntities(Allocator.Temp);
            return found.Length > 0 ? Client.Read<NetOwner>(found.AsSpan()[0]).connection : 0;
        }

        // The room from the bodies the client sees: it is rebuilt only when a member, name, seat, ready mark or the owner changed.
        void Room()
        {
            using var q = Client.Query().With<CoopPlayer>().With<NetOwner>().Build();
            using var found = q.CollectEntities(Allocator.Temp);
            ulong self = 0, key = 14695981039346656037UL;
            foreach (var e in found.AsSpan())
            {
                var p = Client.Read<CoopPlayer>(e);
                ulong id = (ulong)Client.Read<NetOwner>(e).connection;
                if (Client.Has<NetOwnedLocally>(e)) self = id;
                key = Mix(Mix(Mix(Mix(key, id), (ulong)p.seat), p.ready ? 1UL : 0UL), (ulong)p.name.GetHashCode());
            }
            ulong owner = Client.TryGetSingleton<Round>(out var r) ? (ulong)r.owner : 0;
            key = Mix(Mix(key, self), owner);
            if (self == 0 || key == room) return;
            room = key;
            members.Clear();
            foreach (var e in found.AsSpan())
            {
                var p = Client.Read<CoopPlayer>(e);
                members.Add(new LobbyMember((ulong)Client.Read<NetOwner>(e).connection, p.name.IsEmpty ? Coop.CleanName("", p.seat) : p.name.ToString(), p.ready));
            }
            members.Sort(ById);
            Menus.Room(self, owner, members.ToArray());
        }

        static ulong Mix(ulong hash, ulong value) => (hash ^ value) * 1099511628211UL;

        static ushort Port(string option, ushort without) => ushort.TryParse(SessionBootstrap.Arg(option), NumberStyles.None, CultureInfo.InvariantCulture, out var p) ? p : without;

        // Six digits as a person types them, with or without a space; 0 for anything else.
        public static uint Digits(string? text)
        {
            string digits = (text ?? "").Replace(" ", "", StringComparison.Ordinal);
            return digits.Length == 6 && uint.TryParse(digits, NumberStyles.None, CultureInfo.InvariantCulture, out uint code) && code >= 100000 ? code : 0;
        }

        // The address others in the network reach this computer at: the one it would send from. Nothing is sent.
        static string OwnAddress()
        {
            try
            {
                using var socket = new Socket(AddressFamily.InterNetwork, SocketType.Dgram, ProtocolType.Udp);
                socket.Connect(new IPEndPoint(new IPAddress(new byte[] { 192, 0, 2, 1 }), 9));
                return ((IPEndPoint)socket.LocalEndPoint!).Address.ToString();
            }
            catch (SocketException) { return "127.0.0.1"; }
        }

        static ushort FreePort()
        {
            try
            {
                using var socket = new Socket(AddressFamily.InterNetwork, SocketType.Dgram, ProtocolType.Udp);
                socket.Bind(new IPEndPoint(IPAddress.Any, 0));
                return (ushort)((IPEndPoint)socket.LocalEndPoint!).Port;
            }
            catch (SocketException) { return 0; }
        }

        static bool Free(ushort port)
        {
            if (port == 0) return true;
            try
            {
                using var socket = new Socket(AddressFamily.InterNetwork, SocketType.Dgram, ProtocolType.Udp);
                socket.Bind(new IPEndPoint(IPAddress.Any, port));
                return true;
            }
            catch (SocketException) { return false; }
        }
    }

#if JAGE_STEAM
    // The party over Steam (the jage-steam package): lobby, invites and the relay; its room starts the round, so the server begins at once.
    // The server names each member as Steam does, so no client chooses a name the others see.
    public sealed class SteamCoop : IParty
    {
        readonly SteamRelay relay;
        readonly SteamParty party;
        bool hello;

        public SteamCoop(SteamRelay relay)
        {
            this.relay = relay;
            party = new SteamParty(relay) { Slots = Coop.Seats };
            Coop.StartAtOnce = true;
            Coop.MemberName = relay.Name;
        }

        public LobbyMenus Menus => party.Menus;
        public World Server => party.Server;
        public World Client => party.Client;
        public bool Playing => party.Playing;
        public bool Owner => relay.Owner != 0 && relay.Owner == relay.Self;
        public bool Open() => party.Open();

        public void Pump(float seconds)
        {
            party.Pump();
            if (!Playing) { hello = false; return; }
            if (!hello && Sessions.IsJoined(Client)) hello = NetEvents.Send(Client, new Hello { name = Coop.CleanName(relay.Name(relay.Self), 0) });
        }

        public void Back() => party.End();

        public void Leave() => party.Leave();

        // SteamParty.Dispose disposes the relay as well.
        public void Dispose()
        {
            party.Dispose();
            Coop.StartAtOnce = false;
            Coop.MemberName = null;
        }
    }
#endif
}
