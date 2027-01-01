// __NAME__ tests on Jage.Testing: `jage script test --project <this project>` compiles and runs them (JAGE manual, chapter 39).
using System;
using System.Collections;
using System.Globalization;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Text.Json;
using System.Text.RegularExpressions;
using Jage;
using Jage.Collections;
using Jage.Components;
using Jage.Input;
using Jage.Testing;

// the game's systems run in every test's world
[assembly: PlayMode]

namespace __NAME__.Tests
{
    public class CoopTests
    {
        [Test]
        public void SeatsFillFromOneAndAFifthPlayerGetsNone()
        {
            Expect.Equal(1, Coop.FreeSeat(ReadOnlySpan<int>.Empty));
            Expect.Equal(2, Coop.FreeSeat(new[] { 1, 3 }));
            Expect.Equal(0, Coop.FreeSeat(new[] { 4, 2, 3, 1 }));
        }

        [Test]
        public void APropIsHeldAheadAndThrownForwardAndUp()
        {
            Vec3 hold = Coop.HoldPoint(new Vec3(1f, 0f, 2f), 90f);
            Expect.Near(1f + Coop.HoldAhead, hold.x, 1e-4f);
            Expect.Near(Coop.HoldHeight, hold.y, 1e-4f);
            Expect.Near(2f, hold.z, 1e-4f);
            Expect.Less(Vec3.Distance(hold, Coop.PullTo(hold, new Vec3(1f, 0f, 2f), 90f)), 1e-3f, "a prop at its hold point is pulled aside");
            Vec3 round = Coop.PullTo(hold, new Vec3(1f, 0f, 2f), -80f), way = round - hold;
            Expect.Near(0f, way.x, 1e-3f, "a turn right round pulls the prop through its carrier");
            Expect.Greater(way.Length, Coop.HoldAhead * 0.9f);
            Vec3 toss = Coop.ThrowVelocity(180f);
            Expect.Near(-Coop.ThrowSpeed, toss.z, 1e-4f);
            Expect.Near(Coop.ThrowLift, toss.y, 1e-4f);
            Expect.Near(14f, Coop.Carry(Vec3.Zero, new Vec3(0f, 0f, 10f), Vec3.Zero).Length, 1e-3f);
            Vec3 walking = new Vec3(0f, 0f, 4f);
            Expect.Near(4f, Coop.Carry(Vec3.Zero, Vec3.Zero, walking).z, 1e-4f, "a prop at its hold point does not keep its carrier's pace");
            Expect.Near(180f, Math.Abs(Coop.YawOf(Quat.AxisAngle(Vec3.Up, Maths.Radians(180f)))), 1e-3f);
        }

        [Test]
        public void ANameIsTrimmedCleanedAndCut()
        {
            Expect.Equal("Ada Lovelace", Coop.CleanName("  Ada\u0007 Lovelace\n ", 2));
            Expect.Equal("Player 3", Coop.CleanName(" \t\r\n", 3));
            Expect.Equal("", Coop.CleanName("", 0));
            Expect.Equal(Coop.NameLength, Coop.CleanName(new string('x', 40), 1).Length);
        }

        [Test]
        public void NoMenuPausesTheSession()
        {
            using var menus = JsonDocument.Parse(File.ReadAllText("assets/ui/menus/menus.json"));
            Expect.Equal("pause", menus.RootElement.GetProperty("pause").GetString());
            foreach (var screen in menus.RootElement.GetProperty("screens").EnumerateArray())
                Expect.False(screen.TryGetProperty("pauses", out var pauses) && pauses.GetBoolean(), "the screen {0} pauses", screen.GetProperty("id").GetString());
        }

        // No source of the game asks the system who is logged in, and the others read a typed name or none.
        [FrameTest]
        public IEnumerator ANameIsAskedOnceAndNoAccountNameLeavesTheGame()
        {
            foreach (string file in Directory.GetFiles("source", "*.cs"))
                Expect.False(File.ReadAllText(file).Contains("Environment." + "UserName", StringComparison.Ordinal), "{0} reads the computer's account name", file);
            PlayerName.Keep("");
            ushort port = UnusedPort();
            using var host = new LanParty(port);
            var clock = System.Diagnostics.Stopwatch.StartNew();
            double pumped = 0;
            IEnumerator Until(Func<bool> done)
            {
                for (double end = clock.Elapsed.TotalSeconds + 30; !done() && clock.Elapsed.TotalSeconds < end;)
                {
                    double now = clock.Elapsed.TotalSeconds;
                    host.Pump((float)(now - pumped));
                    pumped = now;
                    System.Threading.Thread.Sleep(1);
                    yield return null;
                }
            }
            string Listed()
            {
                var search = Sessions.FindLan(port);
                while (search.Running) System.Threading.Thread.Sleep(5);
                return search.Games.Count == 1 ? search.Games[0].Name : search.Games.Count.ToString(CultureInfo.InvariantCulture) + " games";
            }
            string Said() => host.Client.Read<CoopPlayer>(OwnBody(host.Client)).name.ToString();
            bool Hosted() => Live(host.Client) && OwnSeat(host.Client) > 0 && host.Menus.Invitation.Length != 0;
            void Choose(Jage.Framework.LobbyAction action) => host.Menus.Action!(action, 0);
            Expect.True(host.Menus.Open(), "the lobby did not open");
            yield return Until(() => host.Menus.Visible);

            // going back from the question hosts without a name: the game's title and the seat are all the others read
            Choose(Jage.Framework.LobbyAction.Host);
            yield return Until(() => Jage.Framework.Menus.Current is NameMenu);
            Expect.True(Jage.Framework.Menus.Current is NameMenu, "the first Host asks for no name");
            Expect.False(Live(host.Client), "the game is hosted before the question was answered");
            Jage.Framework.Menus.Back();
            yield return Until(Hosted);
            yield return Until(() => Said().Length != 0);
            Expect.Equal("Player 1", Said());
            Expect.Equal("__TITLE__", LanParty.GameName());
            Expect.True(host.Menus.Invitation.StartsWith("__TITLE__\n", StringComparison.Ordinal), "the room shows another name than the game's title");
            Expect.Equal("__TITLE__", Listed());

            // the next time he is asked again; what he types goes out trimmed and is kept
            host.Leave();
            yield return Until(() => host.Menus.Visible);
            Choose(Jage.Framework.LobbyAction.Host);
            yield return Until(() => Jage.Framework.Menus.Current is NameMenu);
            Expect.True(Jage.Framework.Menus.Current is NameMenu, "the next Host after a game without a name asks for none");
            Jage.Framework.Menus.Current!.Find<Jage.UI.TextField>("player-name")!.Value = "  \u00c4nne ";
            Jage.Framework.Menus.Current!.Button("continue").Focus();
            Jage.Framework.Menus.TopDocument!.Key(Key.Enter);
            yield return Until(Hosted);
            yield return Until(() => Said() != "Player 1" && Said().Length != 0);
            string game = LocalizationManager.Current.Localize("jage.lobby.game").Replace("{name}", "\u00c4nne", StringComparison.Ordinal);
            Expect.Equal("\u00c4nne", Said());
            Expect.Equal(game, LanParty.GameName());
            Expect.Equal(game, Listed());
            Expect.Equal("\u00c4nne", Jage.Framework.Settings.Text("player.name").Value);

            host.Leave();
            yield return Until(() => host.Menus.Visible);
            Choose(Jage.Framework.LobbyAction.Host);
            Expect.True(Live(host.Client), "a player with a name is asked again");
            PlayerName.Keep(new string('\u00c4', Coop.NameLength));
            Expect.Equal(FixedString32Bytes.MaxBytes / 2, PlayerName.Shown.Length, "a long name of wide letters is not cut");
            PlayerName.Keep("");
            Jage.Framework.Menus.Clear();
        }

        [FrameTest]
        public IEnumerator ALostServerShowsTheMainMenuWithTheLobbyOverIt()
        {
            PlayerName.Keep("Ada");
            PartySystem.Begin();
            var party = PartySystem.Current!;
            Expect.True(party is LanParty, "Play together without Steam is no LAN party");
            party.Menus.Action!(Jage.Framework.LobbyAction.Host, 0);
            for (int f = 0; f < 300 && !(party.Client.IsClient() && Sessions.IsJoined(party.Client) && OwnSeat(party.Client) > 0); ++f) yield return null;
            party.Menus.Action!(Jage.Framework.LobbyAction.Ready, 0);
            for (int f = 0; f < 120 && !OwnReady(party.Client); ++f) yield return null;
            party.Menus.Action!(Jage.Framework.LobbyAction.Start, 0);
            for (int f = 0; f < 120 && !party.Playing; ++f) yield return null;
            yield return null;
            Expect.True(party.Playing, "the hosted round did not start");
            Expect.False(Jage.Framework.Menus.IsOpen, "a menu stayed over the round");
            Expect.True(Jage.Framework.Menus.Push<PauseMenu>(), "the pause menu did not open");
            NetWorlds.Destroy(party.Server);
            for (int f = 0; f < 900 && party.Playing; ++f) yield return null;
            yield return null;
            Expect.False(party.Playing, "the round went on without its server");
            Expect.True(party.Menus.Visible, "the lobby did not open after the server was lost");
            Expect.Equal(2, Jage.Framework.Menus.Depth, "the lobby is not over the main menu");
            Jage.Framework.Menus.Pop();
            Expect.True(Jage.Framework.Menus.Current is MainMenu, "back from the lobby shows no main menu");
            PartySystem.End();
            PlayerName.Keep("");
            Jage.Framework.Menus.Clear();
        }

        [FrameTest]
        public IEnumerator AFriendFindsTheGameAndJoinsWithTheCode()
        {
            PlayerName.Keep("Ada");
            ushort port = UnusedPort();
            using var host = new LanParty(port);
            using var friend = new LanParty(port);
            Expect.True(friend.Menus.Open(), "the lobby did not open");
            string Said() => Jage.Framework.Menus.Current!.Find<Jage.UI.Label>("status")!.Text;
            string Sentence(string term) => LocalizationManager.Current.Localize("jage.lobby." + term);
            // the frames of a test run as fast as they can; the network takes the time it takes
            var clock = System.Diagnostics.Stopwatch.StartNew();
            double pumped = 0;
            IEnumerator Until(Func<bool> done)
            {
                for (double end = clock.Elapsed.TotalSeconds + 30; !done() && clock.Elapsed.TotalSeconds < end;)
                {
                    double now = clock.Elapsed.TotalSeconds;
                    host.Pump((float)(now - pumped));
                    friend.Pump((float)(now - pumped));
                    pumped = now;
                    System.Threading.Thread.Sleep(1);
                    yield return null;
                }
            }

            yield return Until(() => friend.Menus.Visible);
            // nobody hosts yet: the friend asks on for longer than a slow host needs, the lobby says so, and going back gives the join up
            friend.Menus.Address = "127.0.0.1";
            friend.Menus.Code = "171717";
            friend.Menus.Action!(Jage.Framework.LobbyAction.Join, 0);
            Expect.Equal(Sentence("asking"), Said());
            double asked = clock.Elapsed.TotalSeconds;
            yield return Until(() => Said() != Sentence("asking") || clock.Elapsed.TotalSeconds > asked + 2);
            Expect.Equal(Sentence("asking"), Said());
            Expect.True(Live(friend.Client), "the join ended while the lobby said that the host is asked");
            friend.Menus.Code = "";
            friend.Menus.Action!(Jage.Framework.LobbyAction.Join, 0);
            Expect.Equal(Sentence("code.missing"), Said());
            Expect.False(Live(friend.Client), "a join without a code left the one before asking");
            friend.Menus.Code = "171717";
            friend.Menus.Action!(Jage.Framework.LobbyAction.Join, 0);
            Expect.Equal(Sentence("asking"), Said());
            Jage.Framework.Menus.Pop();
            yield return Until(() => !Live(friend.Client));
            Expect.False(Live(friend.Client), "the join went on after the player left the lobby");
            Expect.True(friend.Menus.Open(), "the lobby did not open again");
            yield return Until(() => friend.Menus.Visible);
            Expect.Equal("", Said());
            friend.Menus.Address = friend.Menus.Code = "";

            // a second time as well: the ports of the first are free again
            Expect.True(host.Host() && host.Host(), "the host did not start");
            uint code = Sessions.JoinCode(host.Server);
            Expect.True(code is >= 100000 and <= 999999, "the host has no join code");
            yield return Until(() => host.Menus.Invitation.Length != 0);
            Expect.True(host.Menus.Invitation.Contains(LanParty.GameName(), StringComparison.Ordinal) && host.Menus.Invitation.Contains(code.ToString(CultureInfo.InvariantCulture), StringComparison.Ordinal), "the room does not show the game's name and its code");

            friend.Menus.Action!(Jage.Framework.LobbyAction.Find, 0);
            Expect.Equal(Sentence("searching"), Said());
            yield return Until(() => Said() != Sentence("searching"));
            Expect.Equal(Sentence("listed"), Said());

            friend.Menus.Action!(Jage.Framework.LobbyAction.Join, 1);
            Expect.Equal(Sentence("code.missing"), Said());
            friend.Menus.Address = "here";
            friend.Menus.Action!(Jage.Framework.LobbyAction.Join, 0);
            Expect.Equal(Sentence("address.wrong"), Said());
            friend.Menus.Address = "";
            friend.Menus.Code = (code == 171717 ? 171718 : 171717).ToString(CultureInfo.InvariantCulture);
            friend.Menus.Action!(Jage.Framework.LobbyAction.Join, 1);
            yield return Until(() => !Live(friend.Client));
            Expect.Equal(Sentence("code.wrong"), Said());

            // by address, as when no search reaches the host
            friend.Menus.Address = "127.0.0.1";
            for (int tries = 0; tries < 20 && !(Live(friend.Client) && Sessions.IsJoined(friend.Client)); ++tries)
            {
                string digits = Sessions.JoinCode(host.Server).ToString(CultureInfo.InvariantCulture);
                friend.Menus.Code = digits.Substring(0, 3) + " " + digits.Substring(3);
                friend.Menus.Action!(Jage.Framework.LobbyAction.Join, 0);
                yield return Until(() => !Live(friend.Client) || Sessions.IsJoined(friend.Client));
            }
            Expect.True(Live(friend.Client) && Sessions.IsJoined(friend.Client), "the friend did not join with the code");
            using var players = host.Client.Query<CoopPlayer, NetOwner>();
            yield return Until(() => players.EntityCount == 2);
            Expect.Equal(2, players.EntityCount);
            PlayerName.Keep("");
            Jage.Framework.Menus.Clear();
        }

        // A host whose system refuses to send into the network reads it in the room, with the way on a Mac, until a send goes out.
        [FrameTest]
        public IEnumerator AHostTheSystemKeepsOffTheNetworkReadsWhereToAllowIt()
        {
            foreach (string language in new[] { "en", "de" })
            {
                using var terms = JsonDocument.Parse(File.ReadAllText("localization/menus/" + language + ".json"));
                string way = language == "en" ? "System Settings > Privacy & Security > Local Network" : "Systemeinstellungen > Datenschutz & Sicherheit > Lokales Netzwerk";
                foreach (string term in new[] { "empty.lan", "silent", "blocked" })
                    Expect.True(terms.RootElement.GetProperty("terms").GetProperty("jage.lobby." + term).GetProperty("value").GetString()!.Contains(way, StringComparison.Ordinal), "{0} names no way on a Mac in {1}", term, language);
            }
            PlayerName.Keep("Ada");
            // no system sends to port 0
            using var host = new LanParty(UnusedPort()) { Reach = new IPEndPoint(IPAddress.Broadcast, 0) };
            string Said() => Jage.Framework.Menus.Current!.Find<Jage.UI.Label>("status")!.Text;
            string Sentence(string term) => LocalizationManager.Current.Localize("jage.lobby." + term);
            var clock = System.Diagnostics.Stopwatch.StartNew();
            double pumped = 0;
            IEnumerator Until(Func<bool> done)
            {
                for (double end = clock.Elapsed.TotalSeconds + 30; !done() && clock.Elapsed.TotalSeconds < end;)
                {
                    double now = clock.Elapsed.TotalSeconds;
                    host.Pump((float)(now - pumped));
                    pumped = now;
                    System.Threading.Thread.Sleep(1);
                    yield return null;
                }
            }
            Expect.True(host.Menus.Open(), "the lobby did not open");
            LogExpect.Message(Jage.Testing.Severity.Info, new Regex("the system lets this game send nothing into the local network: .+ [(]error -?[0-9]+[)]"));
            Expect.True(host.Host(), "the host did not start");
            yield return Until(() => host.Menus.Visible && Said() == Sentence("blocked"));
            Expect.Equal(Sentence("blocked"), Said());
            host.Menus.Action!(Jage.Framework.LobbyAction.Invite, 0);
            Expect.Equal(Sentence("blocked"), Said());
            host.Reach = new IPEndPoint(IPAddress.Loopback, 9);
            yield return Until(() => Said() != Sentence("blocked"));
            Expect.Equal("", Said());
            PlayerName.Keep("");
            Jage.Framework.Menus.Clear();
        }

        private static bool Live(World world) => world.IsValid && world.IsClient();

        [Test]
        public void AJoinCodeIsSixDigits()
        {
            Expect.Equal(424242u, LanParty.Digits("424242"));
            Expect.Equal(424242u, LanParty.Digits(" 424 242"));
            foreach (string text in new[] { "", "42424", "4242424", "042424", "42424a", "+42424" }) Expect.Equal(0u, LanParty.Digits(text));
        }

        static ushort UnusedPort()
        {
            using var socket = new Socket(AddressFamily.InterNetwork, SocketType.Dgram, ProtocolType.Udp);
            socket.Bind(new IPEndPoint(IPAddress.Any, 0));
            return (ushort)((IPEndPoint)socket.LocalEndPoint!).Port;
        }

        [FrameTest]
        public IEnumerator FourPlayersPlayOverTheLoopback()
        {
            World server = NetWorlds.CreateServer("coop loopback");
            Expect.True(Sessions.HostLocal(server, new ServerSettings { Name = "cooptest", MaxClients = Coop.Seats }));
            return Play(server, "loopback:cooptest");
        }

        [FrameTest]
        public IEnumerator FourPlayersPlayOverUdp()
        {
            World server = NetWorlds.CreateServer("coop udp");
            ushort port = Sessions.Host(server, new ServerSettings { Name = "coopudp", Port = 0, MaxClients = Coop.Seats });
            Expect.Greater((int)port, 0, "the server got no UDP port");
            return Play(server, "udp://127.0.0.1:" + port.ToString(CultureInfo.InvariantCulture));
        }

        [FrameTest]
        public IEnumerator AFigureWalksUpTheRampAndTheStairs()
        {
            World server = NetWorlds.CreateServer("coop climb"), client = NetWorlds.CreateClient("climber");
            Expect.True(Sessions.HostLocal(server, new ServerSettings { Name = "coopclimb", MaxClients = Coop.Seats }));
            Expect.True(Sessions.Join(client, "loopback:coopclimb"), "the climber did not start its join");
            for (int f = 0; f < 900 && !(Sessions.IsJoined(client) && OwnSeat(client) > 0); ++f) yield return null;
            Expect.Greater(OwnSeat(client), 0, "the climber took no seat");
            Expect.True(NetEvents.Send(client, new ReadyChange { ready = true }));
            for (int f = 0; f < 120 && !OwnReady(client); ++f) yield return null;
            Expect.True(NetEvents.Send(client, new RoundOrder { action = Coop.StartRound }));
            for (int f = 0; f < 120 && !Started(new[] { client }); ++f) yield return null;
            Expect.True(Started(new[] { client }), "the round did not start");

            Entity body = Own(server, client);
            foreach (var (what, x) in new[] { ("ramp", 6f), ("stairs", -6f) })
            {
                Expect.True(Physics.Raycast(server, new Vec3(x, 0.05f, 4f), new Vec3(0f, 0f, -1f), 1.2f, out _), "the {0} does not begin on the ground", what);
                float top = HeightAt(server, x, -0.05f);
                Expect.Near(top, HeightAt(server, x, 0.05f), 0.05f, "the {0} does not end at its platform's edge", what);
                Expect.Greater(top, 1f, "no platform behind the {0}", what);
                yield return WalkTo(server, client, x, 4.5f);
                Expect.Near(0f, server.Read<Transform>(body).position.y, 0.05f, "the climber does not stand before the {0}", what);
                yield return WalkTo(server, client, x, -0.8f);
                Expect.Near(top, server.Read<Transform>(body).position.y, 0.05f, "the {0} does not carry the climber up", what);
                yield return WalkTo(server, client, x, 4.5f);
            }
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        }

        static float HeightAt(World world, float x, float z)
            => Physics.Raycast(world, new Vec3(x, 5f, z), new Vec3(0f, -1f, 0f), 10f, out var hit) ? hit.Point.y : float.NegativeInfinity;

        // The player walks to a place on the ground plan without a jump and stands there; what is in the way ends the walk after ten seconds.
        static IEnumerator WalkTo(World server, World client, float x, float z)
        {
            Entity body = Own(server, client);
            for (int f = 0; f < 600; ++f)
            {
                Vec3 way = new Vec3(x, 0f, z) - server.Read<Transform>(body).position;
                if (way.x * way.x + way.z * way.z < 0.09f) break;
                IntentOf(client).yaw = Maths.Degrees(MathF.Atan2(way.x, way.z));
                IntentOf(client).y = 1f;
                yield return null;
            }
            IntentOf(client).y = 0f;
            yield return Wait.Seconds(0.5f);
        }

        // Four clients join, name and ready themselves, the owner starts; one walks, one picks up and throws a crate, one talks on the radio.
        static IEnumerator Play(World server, string endpoint)
        {
            var clients = new World[Coop.Seats];
            for (int i = 0; i < clients.Length; ++i)
            {
                clients[i] = NetWorlds.CreateClient("member " + i.ToString(CultureInfo.InvariantCulture));
                Expect.True(Sessions.Join(clients[i], endpoint), "member {0} did not start its join", i);
            }
            for (int f = 0; f < 900 && !Seated(server, clients); ++f) yield return null;
            Expect.True(Seated(server, clients), "four seated players did not reach every client");
            yield return Wait.Seconds(0.5f);
            foreach (var client in clients)
            {
                Entity body = Own(server, client);
                Expect.Near(0f, Maths.DeltaAngleDegrees(180f, IntentOf(client).yaw), 1f, "the view does not begin the way the player faces");
                Expect.Less(Vec3.Distance(server.Read<Transform>(body).position, SpawnOf(server, server.Read<CoopPlayer>(body).seat)), 0.3f,
                    "seat {0} does not stand on its spawn point", server.Read<CoopPlayer>(body).seat);
                Expect.True(Blocks(server, body), "the server's seat {0} has no body a prop meets", server.Read<CoopPlayer>(body).seat);
                // the figure is 1.2 m wide with its arms
                foreach (var other in clients)
                    if (other != client) Expect.Greater(Vec3.Distance(server.Read<Transform>(body).position, server.Read<Transform>(Own(server, other)).position), 1.2f, "two players start inside each other");
            }
            Expect.True(Blocks(clients[0], OtherBody(clients[0])), "a client's view of another player has no body a prop meets");
            for (int i = 0; i < clients.Length; ++i)
            {
                Expect.True(NetEvents.Send(clients[i], new Hello { name = " Member\n" + i.ToString(CultureInfo.InvariantCulture) + " " }));
                Expect.True(NetEvents.Send(clients[i], new ReadyChange { ready = true }));
            }
            for (int f = 0; f < 120 && !AllReady(clients[0]); ++f) yield return null;
            Expect.True(AllReady(clients[0]), "the ready marks did not come back");
            Expect.Equal("Member0", NameOf(server, Own(server, clients[0])), "the server kept a name as sent");
            Expect.True(clients[0].TryGetSingleton<Round>(out var round) && round.owner > 0 && !round.started);
            Expect.True(NetEvents.Send(Owner(clients, round.owner), new RoundOrder { action = Coop.StartRound }));
            for (int f = 0; f < 120 && !Started(clients); ++f) yield return null;
            Expect.True(Started(clients), "the owner's start did not reach every client");
            Expect.Equal(Coop.Seats, Seats(clients[3]), "the seats are not 1 to 4");

            Entity walker = Own(server, clients[0]);
            Vec3 from = server.Read<Transform>(walker).position;
            IntentOf(clients[0]).y = 1f;
            IntentOf(clients[0]).yaw = 180f;
            yield return Wait.Seconds(1f);
            var seen = FigureOf(clients[2], server.Read<CoopPlayer>(walker).seat);
            Expect.Greater(seen.GetFloat("Speed"), 2f, "the figure another player sees does not walk");
            IntentOf(clients[0]).y = 0f;
            Vec3 to = server.Read<Transform>(walker).position;
            Expect.Greater(from.z - to.z, 1.5f, "the walker went {0} m towards -z", from.z - to.z);

            // right on the stick steps to the view's right, facing -z that is +x
            from = to;
            IntentOf(clients[0]).x = 1f;
            yield return Wait.Seconds(0.5f);
            IntentOf(clients[0]).x = 0f;
            to = server.Read<Transform>(walker).position;
            Expect.Greater(to.x - from.x, 0.4f, "right on the stick went {0} m towards +x, facing -z", to.x - from.x);

            // the crouch is the character's second input and reaches the server's controller
            IntentOf(clients[0]).crouch = true;
            for (int f = 0; f < 60 && !server.Read<ThirdPerson>(walker).crouched; ++f) yield return null;
            Expect.True(server.Read<ThirdPerson>(walker).crouched, "the crouch did not reach the server");
            for (int f = 0; f < 60 && !seen.GetCurrentStateInfo(0).IsName("Crouch"); ++f) yield return null;
            Expect.True(seen.GetCurrentStateInfo(0).IsName("Crouch"), "the figure another player sees does not crouch");
            IntentOf(clients[0]).crouch = false;
            for (int f = 0; f < 60 && server.Read<ThirdPerson>(walker).crouched; ++f) yield return null;
            Expect.False(server.Read<ThirdPerson>(walker).crouched, "the walker stayed crouched");

            // an open menu lets go of the held keys: the walker stops and the radio closes while the round goes on
            IntentOf(clients[0]).y = 1f;
            IntentOf(clients[0]).radio = true;
            yield return Wait.Seconds(0.3f);
            Expect.True(server.Read<CoopPlayer>(walker).radio, "the radio key did not reach the server");
            Expect.True(Jage.Framework.Menus.Push<PauseMenu>(), "the pause menu did not open");
            yield return Wait.Seconds(0.25f);
            Vec3 paused = server.Read<Transform>(walker).position;
            yield return Wait.Seconds(0.25f);
            Expect.Less(Vec3.Distance(paused, server.Read<Transform>(walker).position), 0.05f, "the walker walked on behind the pause menu");
            Expect.False(server.Read<CoopPlayer>(walker).radio, "the radio stayed open behind the pause menu");
            Expect.False(IntentOf(clients[0]).talk || IntentOf(clients[0]).radio, "push to talk stayed held behind the pause menu");
            Expect.True(Started(clients), "the pause menu stopped the round");
            Jage.Framework.Menus.Clear();

            Entity thrower = Own(server, clients[1]);
            Entity crate = Crate(server);
            yield return Grab(server, clients[1], crate);
            yield return Wait.Seconds(0.5f);
            Expect.Near(Coop.HoldHeight, server.Read<Transform>(crate).position.y - server.Read<Transform>(thrower).position.y, 0.35f);

            // a sprint with the crate in the hands: no more corrections than an empty-handed sprint, the crate at the hands on both ends
            Entity runner = Own(server, clients[3]);
            ulong carried = NetWorlds.Statistics(clients[1]).Corrections, empty = NetWorlds.Statistics(clients[3]).Corrections;
            Vec3 start = server.Read<Transform>(thrower).position, runnerStart = server.Read<Transform>(runner).position;
            foreach (int i in new[] { 1, 3 }) { IntentOf(clients[i]).yaw = 0f; IntentOf(clients[i]).y = 1f; IntentOf(clients[i]).sprint = true; }
            yield return Wait.Seconds(2f);
            Expect.Greater(Vec3.Distance(start, server.Read<Transform>(thrower).position), 10f, "the carrier did not sprint 10 m in 2 s");
            Expect.Less(Vec3.Distance(server.Read<Transform>(crate).position, HoldOf(server, thrower)), 0.3f, "the server's crate trails its sprinting carrier");
            Expect.Less(Vec3.Distance(ClientCrate(clients[1]), HoldOf(clients[1], OwnBody(clients[1]))), 0.05f, "the carrier's client does not draw the crate at its hands");
            ulong carriedCorrections = NetWorlds.Statistics(clients[1]).Corrections - carried, emptyCorrections = NetWorlds.Statistics(clients[3]).Corrections - empty;
            Expect.LessOrEqual(carriedCorrections, emptyCorrections, "a sprint with the crate corrected {0} times, one without {1}", carriedCorrections, emptyCorrections);
            Expect.Greater(Vec3.Distance(runnerStart, server.Read<Transform>(runner).position), 10f, "the empty-handed runner did not sprint 10 m in 2 s");
            foreach (int i in new[] { 1, 3 }) { IntentOf(clients[i]).y = 0f; IntentOf(clients[i]).sprint = false; }
            yield return Wait.Seconds(0.5f);
            Vec3 held = server.Read<Transform>(crate).position;
            ++IntentOf(clients[1]).tosses;
            for (int f = 0; f < 60 && server.Read<Prop>(crate).holder != 0; ++f) yield return null;
            Expect.Equal(0, server.Read<Prop>(crate).holder, "the crate was not thrown");
            yield return Wait.Seconds(0.4f);
            Expect.Greater(Vec3.Distance(held, server.Read<Transform>(crate).position), 2f, "the thrown crate stayed near the hands");

            IntentOf(clients[2]).radio = true;
            int talker = server.Read<NetOwner>(Own(server, clients[2])).connection;
            for (int f = 0; f < 60 && !Radio(clients[0], talker); ++f) yield return null;
            Expect.True(Radio(clients[0], talker), "the radio did not reach the others' voice speakers");
            foreach (var client in clients) Expect.Equal(Coop.Seats - 1, Speakers(client), "a client has no voice speaker for each other player");

            // the owner leaves with the crate in its hands: the crate falls free, another player owns the round and picks it up, a late player takes the seat
            IntentOf(clients[2]).radio = false;
            int ownerIndex = Array.IndexOf(clients, Owner(clients, round.owner));
            Entity leaver = Own(server, clients[ownerIndex]);
            int seat = server.Read<CoopPlayer>(leaver).seat, gone = server.Read<NetOwner>(leaver).connection;
            yield return Grab(server, clients[ownerIndex], crate);
            // the party's leave: the close goes out, then the world goes
            NetWorlds.Disconnect(clients[ownerIndex]);
            int frames = 0;
            for (; frames < 150 && Sessions.IsJoined(clients[ownerIndex]); ++frames) yield return null;
            NetWorlds.Destroy(clients[ownerIndex]);
            for (; frames < 60 && server.Read<Prop>(crate).holder != 0; ++frames) yield return null;
            Expect.Equal(0, server.Read<Prop>(crate).holder, "the crate of a player who left stayed held");
            Expect.Equal(1f, server.Read<RigidBody>(crate).gravity_scale, "the crate of a player who left does not fall");
            World stay = clients[(ownerIndex + 1) % clients.Length];
            for (int f = 0; f < 60 && OwnerOf(server) == gone; ++f) yield return null;
            Expect.True(OwnerOf(server) != gone && OwnerOf(server) != 0, "the round kept the owner who left");
            yield return Grab(server, stay, crate);
            World late = NetWorlds.CreateClient("late member");
            Expect.True(Sessions.Join(late, endpoint), "the late member did not start its join");
            for (int f = 0; f < 600 && !(Sessions.IsJoined(late) && OwnSeat(late) == seat && Started(new[] { late })); ++f) yield return null;
            Expect.Equal(seat, OwnSeat(late), "the late member did not take the free seat");
            Expect.True(Started(new[] { late }), "the late member did not join the running round");
            clients[ownerIndex] = late;

            // the owner takes everyone back to the lobby: the round stops, nobody is ready, nobody left
            World owner = Owner(clients, OwnerOf(server));
            Expect.True(NetEvents.Send(owner, new RoundOrder { action = Coop.BackToLobby }));
            for (int f = 0; f < 120 && AnyStarted(clients); ++f) yield return null;
            foreach (var client in clients)
            {
                Expect.True(client.TryGetSingleton<Round>(out var r) && !r.started, "a client still plays after the owner went back to the lobby");
                Expect.True(Sessions.IsJoined(client), "a client left with the round");
            }
            Expect.False(AnyReady(server), "the ready marks stayed after the round");
            Expect.Equal(Coop.Seats, Seats(server), "the group did not stay together");
            TestRun.WriteLine(endpoint + ": the crate of the leaving owner fell free after " + frames.ToString(CultureInfo.InvariantCulture) + " frames of the leave; corrections in a 2 s sprint: " +
                carriedCorrections.ToString(CultureInfo.InvariantCulture) + " with the crate, " + emptyCorrections.ToString(CultureInfo.InvariantCulture) + " without");
            foreach (var client in clients) NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        }

        // The client's body picks up a prop the server puts before its chest.
        static IEnumerator Grab(World server, World client, Entity prop)
        {
            Entity body = Own(server, client);
            var at = server.Read<Transform>(body);
            // at chest height just outside the capsule, nearer than any prop of the yard
            server.Get<Transform>(prop).position = at.position + Coop.Facing(Coop.YawOf(at.rotation)) * 0.7f + Vec3.Up;
            server.Get<RigidBody>(prop).linear_velocity = Vec3.Zero;
            yield return Wait.Frames(2);
            ++IntentOf(client).grabs;
            for (int f = 0; f < 60 && server.Read<CoopPlayer>(body).held != prop; ++f) yield return null;
            Expect.True(server.Read<CoopPlayer>(body).held == prop, "the prop was not picked up");
            Expect.Equal(server.Read<NetOwner>(body).connection, server.Read<Prop>(prop).holder);
        }

        static Vec3 HoldOf(World world, Entity body)
        {
            var at = world.Read<Transform>(body);
            return Coop.HoldPoint(at.position, Coop.YawOf(at.rotation), Coop.Stance(world, body));
        }

        static Entity OwnBody(World client)
        {
            using var q = client.Query().With<CoopPlayer>().With<NetOwnedLocally>().Build();
            using var found = q.CollectEntities(Allocator.Temp);
            return found.Length > 0 ? found.AsSpan()[0] : Entity.Null;
        }

        static bool OwnReady(World client)
        {
            Entity body = OwnBody(client);
            return !body.IsNull && client.Read<CoopPlayer>(body).ready;
        }

        static int OwnSeat(World client)
        {
            Entity body = OwnBody(client);
            return body.IsNull ? 0 : client.Read<CoopPlayer>(body).seat;
        }

        static Vec3 ClientCrate(World client)
        {
            using var q = client.Query<Prop, Transform>();
            using var found = q.CollectEntities(Allocator.Temp);
            foreach (var e in found.AsSpan()) if (client.Read<Prop>(e).holder != 0) return client.Read<Transform>(e).position;
            Expect.Fail("the client sees no held prop");
            return Vec3.Zero;
        }

        // a ray at chest height from 2 m in front meets the player's capsule
        static bool Blocks(World world, Entity body)
        {
            Vec3 chest = world.Read<Transform>(body).position + Vec3.Up;
            return Physics.Raycast(world, chest + new Vec3(0f, 0f, -2f), new Vec3(0f, 0f, 1f), 3f, out var hit) && (hit.Body == body || hit.Collider == body);
        }

        static Entity OtherBody(World client)
        {
            using var q = client.Query().With<CoopPlayer>().Without<NetOwnedLocally>().Build();
            using var found = q.CollectEntities(Allocator.Temp);
            Expect.Greater(found.Length, 0, "a client sees no other player");
            return found.AsSpan()[0];
        }

        // the figure a client shows for a seat
        static Jage.Animation.Animator FigureOf(World client, int seat)
        {
            using var q = client.Query<CoopPlayer, Animator>();
            using var found = q.CollectEntities(Allocator.Temp);
            foreach (var e in found.AsSpan()) if (client.Read<CoopPlayer>(e).seat == seat) return Jage.Animation.Animators.Of(client, e);
            Expect.Fail("a client shows no figure of seat {0}", seat);
            return default;
        }

        static Vec3 SpawnOf(World world, int seat)
        {
            using var q = world.Query<SpawnPoint, Transform>();
            using var found = q.CollectEntities(Allocator.Temp);
            foreach (var e in found.AsSpan()) if (world.Read<SpawnPoint>(e).seat == seat) return world.Read<Transform>(e).position;
            Expect.Fail("no spawn point of seat {0}", seat);
            return Vec3.Zero;
        }

        static int OwnerOf(World server) => server.TryGetSingleton<Round>(out var r) ? r.owner : 0;

        static string NameOf(World world, Entity body) => world.Read<CoopPlayer>(body).name.ToString();

        static bool AnyReady(World server)
        {
            using var q = server.Query<CoopPlayer, NetOwner>();
            using var found = q.CollectEntities(Allocator.Temp);
            foreach (var e in found.AsSpan()) if (server.Read<CoopPlayer>(e).ready) return true;
            return false;
        }

        static ref Intent IntentOf(World client)
        {
            Expect.True(client.TryGetSingletonEntity<Intent>(out var e));
            return ref client.Get<Intent>(e);
        }

        static bool Seated(World server, World[] clients)
        {
            foreach (var client in clients)
                if (!Sessions.IsJoined(client) || Seats(client) != Coop.Seats) return false;
            return Seats(server) == Coop.Seats;
        }

        static int Seats(World world)
        {
            using var q = world.Query<CoopPlayer, NetOwner>();
            using var found = q.CollectEntities(Allocator.Temp);
            int mask = 0;
            foreach (var e in found.AsSpan()) mask |= 1 << world.Read<CoopPlayer>(e).seat;
            return mask == 0b11110 ? Coop.Seats : 0;
        }

        static bool AllReady(World client)
        {
            using var q = client.Query<CoopPlayer, NetOwner>();
            using var found = q.CollectEntities(Allocator.Temp);
            int ready = 0;
            foreach (var e in found.AsSpan()) if (client.Read<CoopPlayer>(e).ready && !client.Read<CoopPlayer>(e).name.IsEmpty) ++ready;
            return ready == Coop.Seats;
        }

        static bool Started(World[] clients)
        {
            foreach (var client in clients)
                if (!client.TryGetSingleton<Round>(out var r) || !r.started) return false;
            return true;
        }

        static bool AnyStarted(World[] clients)
        {
            foreach (var client in clients)
                if (client.TryGetSingleton<Round>(out var r) && r.started) return true;
            return false;
        }

        static World Owner(World[] clients, int connection)
        {
            foreach (var client in clients)
            {
                using var q = client.Query().With<CoopPlayer>().With<NetOwnedLocally>().Build();
                using var found = q.CollectEntities(Allocator.Temp);
                if (found.Length > 0 && client.Read<NetOwner>(found.AsSpan()[0]).connection == connection) return client;
            }
            Expect.Fail("no client owns connection {0}", connection);
            return clients[0];
        }

        // The server's body of the player a client world plays.
        static Entity Own(World server, World client)
        {
            using var q = client.Query().With<CoopPlayer>().With<NetOwnedLocally>().Build();
            using var found = q.CollectEntities(Allocator.Temp);
            Expect.Equal(1, found.Length, "a client owns one body");
            int connection = client.Read<NetOwner>(found.AsSpan()[0]).connection;
            using var bodies = server.Query<CoopPlayer, NetOwner>();
            using var all = bodies.CollectEntities(Allocator.Temp);
            foreach (var e in all.AsSpan())
                if (server.Read<NetOwner>(e).connection == connection) return e;
            Expect.Fail("the server has no body of connection {0}", connection);
            return Entity.Null;
        }

        static Entity Crate(World server)
        {
            using var q = server.Query<Prop, RigidBody>();
            using var found = q.CollectEntities(Allocator.Temp);
            foreach (var e in found.AsSpan()) if (server.Read<Prop>(e).kind == 0) return e;
            Expect.Fail("the server spawned no crate");
            return Entity.Null;
        }

        static bool Radio(World client, int talker)
        {
            using var q = client.Query<Voice, CoopPlayer>();
            using var found = q.CollectEntities(Allocator.Temp);
            foreach (var e in found.AsSpan())
            {
                var s = client.Read<VoiceSpeaker>((Entity)client.Read<Voice>(e).speaker);
                if (s.player == talker) return s.radio && s.seat == (uint)client.Read<CoopPlayer>(e).seat;
            }
            return false;
        }

        // the other players' voices, each at its figure's head
        static int Speakers(World client)
        {
            using var q = client.Query<Voice, CoopPlayer>();
            using var found = q.CollectEntities(Allocator.Temp);
            int count = 0;
            foreach (var e in found.AsSpan())
            {
                var head = (Entity)client.Read<Voice>(e).speaker;
                var s = client.Read<VoiceSpeaker>(head);
                bool atHead = Math.Abs(client.Read<Transform>(head).position.y - Coop.HeadHeight) < 1e-4f;
                if (s.player == client.Read<NetOwner>(e).connection && s.seat > 0 && atHead) ++count;
            }
            return count;
        }
    }
}
