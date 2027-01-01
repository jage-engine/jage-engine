---
title: Make a four-player co-op game on Steam
summary: Add a friends-only lobby to a framework game, ready four players and join the owner's world over Steam relay.
category: user-guide
level: intermediate
minutes: 35
---

# Make a four-player co-op game on Steam

Start with a game from [Your first 3D game](01-quickstart.md), or with the co-op template below, which has all of this guide built in. One player runs the server and a local client. Three friends each run a client. Use the same game code, assets and network settings on every machine.

The steps for Steam need the jage-steam package, which is not in the JAGE zip. Without it, the co-op template plays in the local network with a join code, as the next section shows.

## Start from the co-op template

Run `jage new Crew --template coop`. The project is a framework game for up to four players: a yard to walk and jump in, crates and balls to pick up and throw, proximity voice with a radio, the lobby screens of this guide, and a pause menu that never stops the round.

- `source/Party.cs` holds the party. With the jage-steam package (`jage package add` with the package's folder) `source/Crew.csproj` defines `JAGE_STEAM`, and `PartySystem` opens `SteamCoop`, which wraps the `SteamParty` below, at the first frame and pumps it during the menus, as **Add the lobby** says: an invitation accepted while the main menu shows joins that lobby, and a game Steam starts from an invitation goes straight to it. **Back to the lobby** in the owner's pause menu ends the round with the group kept (`party.End()`), **Leave the game** leaves the lobby and the game keeps listening for invitations. Without the package, or with the game word `--lan`, it is `LanParty`, the party of the local network: **Host a game** opens a lobby with the name of the game, a join code of six digits and the address of this computer, **Find games** lists the hosts of the network, and **Join** lets a friend in with the code. While the Steam party runs, `-- --host` and `-- --join` are ignored; add `--lan` for them. When Steam is not running, the lobby says so and the local network stays.
- `source/Coop.cs` installs every networked world: the level from `scenes/main`, the player, crate, ball and round ghosts, and the server's or the client's systems. `source/Server.cs` seats the players, cleans the names (over Steam it takes each member's name from Steam), keeps ready marks, starts and stops the round, moves the props and frees a prop whose carrier left. `source/Client.cs` reads `assets/input/controls.actions.json` and lets go of every key while a menu is open or the window lost focus, places the character package's camera rig on the own body, draws each player as the figure of `assets/models/figure` in the shirt colour of its seat (`source/Walker.cs` holds its hands out to a carried prop), adds a `VoiceSpeaker` at each other player's head and fills the HUD of `assets/ui/hud.xml`.
- `source/Menus.cs` and `assets/ui/menus/menus.json` hold the main and pause menus; `assets/settings/settings.json` turns on the voice rows of the audio options, whose activity mode opens the microphone at the join.
- `tests/CoopTests.cs` walks a player up the ramp and the stairs, and it runs four players over the loopback and over UDP in one process: join, ready, start, walk, right on the stick, crouch, a pause menu that lets go of the keys, a sprint with a crate in the hands, a throw, the radio, a carrier who leaves, a late player, and back to the lobby. Run them with `jage script test --project .`.

### Play together in the local network

Two people can play in the same network without Steam and without any setting. This works in `jage play` and in a finished build alike.

1. One player chooses **Play together**, then **Host a game**. The lobby shows the join code.
2. The other chooses **Play together**, then **Find games**, and sees the host's game.
3. The other types the six digits into **Join code** and selects **Join**.

![The lobby of the co-op game: Host a game, Find games, the fields Address and Join code and the button Join](pictures/08/lobby.png)

- The first **Host a game** or **Join** asks each player for a name. The others read it in the lobby and in the game, and the hosted game is called "Ada's game" in their list. The game keeps the name, and **Options > Game** changes it. A player who types none is Player 1 to Player 4, his game has the title of your game, and the game asks him again the next time. The name of the computer's account is never used. Over Steam each player has his Steam name.
- The list stays empty: type the address from the host's lobby into the address field, type the code and select **Join**. Some networks keep their devices apart, guest networks for example.
- macOS asks each player once whether the game may find devices in the local network, with the reason in `player.usage.local_network` of `project.json`. Choose **Allow** and search again. A player who chose otherwise changes it in **System Settings > Privacy & Security > Local Network**. The lobby names that way when no game answers, when the host does not answer, and to a host whose game the system keeps off the network.
- The host's computer has a firewall: let the game through. It listens on the UDP ports 7800 and 47800.
- While the lobby says that it asks the host, wait: a host whose game still loads answers a little later. Without an answer the join ends after 12 seconds, and going back from the lobby ends it at once.
- The lobby says in a sentence when the code is wrong, the host does not answer, the host plays another version or the game is full. Its texts are in `localization/menus`.

To start two instances from a terminal, give one the game words `-- --host --join-code 424242 --name Ada` and the other `-- --join 127.0.0.1 --join-code 424242 --name Bea`. The manual's section [Play in the local network](../manual/29-hosting.md) has the C# lines for a game of your own.

Over Steam no code is needed; Steam authenticates every member.

The first time you select **Host a game**, Windows asks whether public and private networks may access the game. The question names your game and says "Publisher: Unknown". A Mac asks only when its firewall is on. Select **Allow** if friends are to join. After **Cancel** you can still play on your own computer, but nobody else can join, and Windows does not ask again. To allow the game afterwards, open **Windows Security > Firewall & network protection**, where the network you use is marked as active, and select **Allow an app through firewall**. Select **Change settings**, then tick the box in front of the game and the box of that network, **Private** or **Public**. Both are needed: without the box in front of the name the game stays blocked. A built game is listed there as its program, `<Name>.exe`.

## Step 1: Prepare a development build

1. Enable the framework with `settings.framework` in the project's `project.json`. To start with a clean framework game, run `jage new Harbour --framework`.
2. Build the jage-steam package against this engine with the build properties `JageSteamCoop=true` and `JageFramework=true`. Reference its Jage.Steam assembly from the game. Follow the module manual to build the native jage_steam plug-in for each desktop platform. Bundle it alongside the game's licensed Steam runtime and sign the macOS app with both libraries inside.
3. For the first rehearsal, build the test plug-in with `JAGE_STEAM_DEVELOPMENT=ON`. Keep that switch off when distributing the game. Set the environment variable `JAGE_STEAM_PLUGIN` to the absolute path of the native plug-in. Run `jage steam lobby invite`, `jage steam lobby join` and `jage steam lobby kick`. Each runs two fake players and prints a JSON result. Run `jage net simulate --link steam --clients 3 --profile d21 --json` to exercise three simultaneous remote clients.
4. For a join while the game is running, enable the Steam overlay and use development app id 480 on each machine. For an invitation that starts the game, use an app owned by both accounts with a launch entry for this build. Set its rich presence token `#Jage_Status` to `%status%`. App 480 starts the sample game. Use your own app id and Steam launch configuration for distribution. A release must refuse 480.

## Step 2: Add the lobby

Register one system with `game.Add(new PartySystem())` in your game's `Setup`. Keep it on the main game world and pumping during menus. The party owns the Steam connection and its network worlds.

```csharp
using Jage;
using Jage.Steam;

public sealed class PartySystem : ISystem
{
    private SteamParty? party;

    public void Declare(SystemBuilder b) => b.Name("Harbour.party").Doc("drives the lobby");

    public void OnCreate(World world)
    {
        var steam = SteamRelay.Open(480);
        if (steam == null) return;
        party = new SteamParty(steam) { Slots = 4, Visibility = SteamVisibility.FriendsOnly };
        party.Open();
    }

    public void OnUpdate(ref SystemContext ctx) => party?.Pump();
    public void OnDestroy() => party?.Dispose();
}
```

Show a sign-in message in your own front end if opening Steam fails. To localize the friends-list text, set `LobbyStatus` and `PlayingStatus` before opening the party. For an in-game friends picker, pass the selected Steam id to `steam.Invite(friendId)`. For public discovery set `Visibility` to `SteamVisibility.Public`. Players can then select **Find games**, move between results and select **Join**.

## Step 3: Choose the route

Leave `DirectEndpoint` empty for relay play. For a LAN game, set `party.DirectEndpoint = "10.0.0.20:7800";` on the host before starting, using its own address. This shares the address with readers of the lobby data. Each member tries direct UDP, then uses the relay if the endpoint does not answer. Both routes require Steam authentication. Private and invisible rooms omit the friends-list join link. Use **Invite friends** for a private room.

## Step 4: Start a round

1. Select **Host a game**. Check your name and owner marker, then select **Invite friends**. Choose three friends in the overlay. Each friend accepts the invitation or uses **Join Game** on your Steam profile.
2. Check all four names. Each player selects **Ready**, including the host. **Start game** becomes available to the owner when everyone is ready.
3. When `party.Playing` becomes true, use `party.Server` on the owner for authoritative gameplay and `party.Client` on every machine for local input and presentation. Wait for client admission before sending gameplay input. Follow [Hosting](../manual/29-hosting.md) for the session and [Replication](../manual/27-replication.md) for the objects to spawn. Verify that one movement from each player appears on all four screens. When the owner's machine loads a level for a while, the members keep the session: show "Waiting for the host" while the connection entity of `party.Client` has `NetServerStanding`, whose `seconds` say how long already. For proximity or radio chat, follow [Talk to other players](06-physics-audio-build.md#talk-to-other-players) with the same server and client worlds.
4. Call `party.End()` on the owner to stop the round and stay together. Select **Ready** again for the next round or to reconnect after losing the host connection. Call `party.Leave()` to leave the room. If ownership changes during play, return to the lobby and start a fresh round with the new owner.

To check invitation handling, close one friend's game before inviting them. Steam must launch that game with the lobby id. Repeat with the game running to exercise the callback path. Keep the two recordings separate and leave tickets and connection grants out of logs.
