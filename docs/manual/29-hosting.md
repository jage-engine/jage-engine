# 29 - Hosting: hosted servers, joined clients, admission, the session bootstrap

## Game guide - Host a multiplayer game

A hosted session lets a server decide which players enter a world. Use it when the game needs to control admission, spawn a character or reconnect a player.

### Start a server

The following example assumes a game that handles `--server` and `--port` in its startup code. Arguments after the second pair of hyphens go to the game.

```sh
jage serve . -- --server lobby --port 7800
```

1. Start the server with the same game and engine versions as the client.
2. Wait for `NetListening` before offering a connection.
3. Join from the game's client and check the admission result before accepting gameplay events.

The server and every client can run from the same project on one machine. Each process keeps its log and its saved data in a folder of its own: the server's is `server`, the first client's `client`, a second client's `client-2`.

Start a client that hosts the session for others with `--role host`, and it writes `host`. The numbers follow the order of starts: a client that starts while no other client runs writes `client`, whoever played there before. To give a player a data folder that stays theirs, set `JAGE_USER_DATA_DIR` to an absolute folder before you start the game.

```sh
jage play . --role host
JAGE_USER_DATA_DIR="$PWD/anne-data" jage play .
```

### Let browsers join

A page joins the same server as your desktop clients: one world, one admission, the same tickets. Give the server two more ports, the names it is reached by and the sites whose pages may connect.

```sh
jage serve . -- --server lobby --port 7800 --websocket 7801 --webtransport 7802 \
    --web-host play.example --web-origin "$SITE" --cert chain.pem --cert-key key.pem
```

`SITE` is the origin of the page that holds the game, as the browser's address bar starts: the scheme `https`, the name and a port if there is one.

| `ServerSettings` | Option | What it is |
|---|---|---|
| `WebSocketPort` | `--websocket <port>` | WebSocket without TLS, for a TLS proxy in front of the server; 0 takes a free port |
| `WebSocketBind` | `--websocket-bind <address>` | the interface of that port; without it only a proxy on the same machine reaches the port |
| `WebProxies` | `--web-proxy <address>`, repeated | the numeric addresses of TLS proxies on other machines |
| `WebTransportPort` | `--webtransport <port>` | WebTransport on UDP with the server's own certificate; 0 takes a free port |
| `WebHosts` | `--web-host <name>`, repeated | the names pages address the server by, without a port |
| `WebOrigins` | `--web-origin <origin>`, repeated | the sites whose pages may connect |
| `WebCertificate`, `WebCertificateKey` | `--cert <file>`, `--cert-key <file>` | the PEM certificate chain of WebTransport and its key, ECDSA P-256; only the server's user may read the key file |

Set at least one host and one origin, or the server does not start. A single `*` in a list allows any.

Let your proxy set the header `X-Forwarded-For` to the player's address, or append the address to it. It must never pass on the header a player sent as it is. The server counts players who have not joined yet by address, and closes a connection whose player has not joined after 10 seconds. When every place is taken, the oldest connection without a joined player closes for a new one.

1. Start the server. Its log names one endpoint for each web port. Pages reach the WebSocket port through your TLS proxy, so their endpoint is the proxy's name with the scheme `wss`.
2. Sign the player in with your account service and get a ticket.
3. Join with the endpoint and the ticket. `https` endpoints use WebTransport, `wss` endpoints use WebSocket.
4. Some networks carry no WebTransport. When the connection reads `Disconnected` before the player was in game, join again over the `wss` endpoint with a new ticket.

```csharp
if (!Sessions.Join(client, endpoint, ticket)) ShowOffline();
```

A C++ game calls `connect_web` on its session with the same endpoint and ticket.

To try it on one machine, leave out `--cert`. The server then signs a certificate for 14 days, and the endpoint in its log ends in the certificate's hash. Join with that whole text.

Everything a page ships can be read by its players. Keep the token key with the account service, which hands each signed-in player a ticket.

### Play in the local network

Players in one network can join each other without a store, an account or a server of yours. One player hosts under a name. The host's screen shows six digits, the join code. The others look for the game, type the code and are in.

Host a server world under a name:

```csharp
ushort port = Sessions.Host(server, new ServerSettings { Name = "harbour", MaxClients = 4, Lan = "Ada's harbour" });
```

Show the code in your lobby. Read it again for every frame you show it, because the host may replace it while it runs:

```csharp
uint code = Sessions.JoinCode(server);
```

The host's own player joins in the same program and needs no code. Give `Sessions.Join` the computer's own address with the port that `Sessions.Host` answered, as `LanParty.Host` in the template `coop` does.

Look for games on the other computers. The search runs in the background, so no frame waits for it. Read its games while it runs:

```csharp
LanSearch search = Sessions.FindLan();
foreach (LanGame game in search.Games) Show(game.Name, game.Players, game.MostPlayers);
```

`search.Running` is false once it has ended, after a second and a half when you name no other time. `search.Cancel()` ends it earlier.

Join a game from the list, or one at an address the player typed:

```csharp
Sessions.Join(client, game, code);
if (LanGame.At(addressField.Value) is { } typed) Sessions.Join(client, typed, code);
```

Then ask each frame how the join stands, and give each end a sentence of its own:

```csharp
switch (Sessions.LanJoin(client))
{
    case LanJoinState.Asking: Say("Asking the host to let you in..."); break;
    case LanJoinState.Joined: StartGame(); break;
    case LanJoinState.WrongCode: Say("The join code is wrong."); break;
    case LanJoinState.NoAnswer: Say("The host does not answer."); break;
    case LanJoinState.OtherVersion: Say("The host plays another version."); break;
    case LanJoinState.Full: Say("The game is full."); break;
    case LanJoinState.Waits: Say("The host takes no code right now. Try again in a moment."); break;
    case LanJoinState.Refused or LanJoinState.Closed: Say("The join did not work."); break;
}
```

The host has 12 seconds to answer. It answers while its game still loads, too, so the wait is short when the address is right. A player who no longer wants to wait gives up with `NetWorlds.Disconnect(client)`. The join ends at once.

A join that ended leaves the client world as it was, so the player can correct the code and join again.

A dedicated server takes the same three values from its command line:

| `ServerSettings` | Option | What it is |
|---|---|---|
| `Lan` | `--lan <name>` | the name players see in the search |
| `JoinCode` | `--join-code <n>` | the six digits the server starts with; without them it draws its own |
| `DiscoveryPort` | `--discovery-port <n>` | the UDP port that answers searches, 47800 without it |

**Ports.** The host uses two UDP ports: the game's own, 7800 without a setting, and 47800 for searches and joins. If the host's computer has a firewall, let the game through or open both. Two games that host on one computer need two values of `DiscoveryPort`. `FindLan` lists the one on the port you give it, and the other is reached by its address with a colon and the port behind it.

**The question of the system.** macOS 15 and iOS ask the player once whether the game may find devices in the local network. Write the reason they show into `player.usage.local_network` of your project settings. The question comes with the first search, the first join or the first hosted game, and what the game did at that moment may have found nothing, so offer the search again.

A player who said no changes it under **System Settings > Privacy & Security > Local Network**. Until then the system sends nothing of the game into the network. Searches find nothing, joins get no answer, and a game he hosts is not found.

Tell the players so: the template `coop` names the way in its lobby when no game answers, and a host whose game the system keeps off the network reads it in the room.

Start a finished game with a double click, so that macOS can ask. `jage play` in a terminal needs no answer. A finished game started from a terminal or over SSH is different: macOS 27.2.1 kept it off the network without a question, and macOS 27.3.1 let it in.

On iOS a search also needs Apple's multicast entitlement, `com.apple.developer.networking.multicast`. Apple gives it to your developer account on request, and it comes into the game with your provisioning profile. Joining by address and code works without it.

**If the search finds nothing.** Guest networks and some routers keep their devices apart, and a search stays in its own part of a large network. Offer a field for the address, as the template `coop` does: its lobby shows the host's address beside the code.

### Trace a join

```text
connect -> admission request -> approval -> player spawn
                            -> refusal  -> disconnect
```

| Component | Signal |
|---|---|
| `NetServerInfo` | The hosted world's name and port |
| `NetAdmission` | A new connection needs a decision |
| `NetApproved` | The server has accepted the connection |
| `NetDisconnectRequest` | The connection should close |
| `NetClientStanding` | The player's machine takes no step or his app is in the background, for `seconds` so far (chapter 27, "Connection events and disconnect reasons") |

A client can receive a welcome before the server decides whether to admit it. Check approval on the server before giving the player control.

## Engine reference

See [Server authority and cheat protection](53-cheat-protection.md) for holding admission until protection providers verify the player.

Hosting is the layer of `engine/replication` (`jage/replication/hosting.hpp`, `src/hosting.cpp`) that turns replication's sessions (chapter 27) into the play modes of a game: a hosted server that admits each connection, a joined client that goes in game on its own and steers its player, the claims a connect token carries, the identity of a body, and the bootstrap that picks a process's role from its command line. It is JAGE's own design.

| Piece | C++ | C# |
|---|---|---|
| a hosted server | `host(Session&, name)` | `Sessions.Host(world, ServerSettings)`, `ServerSettings.Next` |
| a joined client | `join(Session&)`, then `connect`, `connect_udp` or `connect_web` | `Sessions.Join(world, endpoint, ticket)`, `Sessions.IsJoined` |
| the claims of a connect token | `NetTicket`, `ticket_of`, `write_ticket` | `NetTicket` (`IsEmpty`, `GameMaster`, `GameMasterFlag`) |
| a game of the local network | `SessionOptions::lan` with `Session::listen_udp`, `lan()->join_code()` | `ServerSettings.Lan`, `Sessions.JoinCode(world)` |
| a join by code | `net::lan_search`, `Session::join_lan`, `lan_join()` | `Sessions.FindLan`, `Sessions.Join(world, lanGame, joinCode)`, `Sessions.LanJoin(world)` |
| a ticket issued in this process | `issue_ticket`, `environment_token_key` | `Sessions.IssueTicket(endpoint, claims[, key, keyId][, expireSeconds])` |
| process roles | | `SessionBootstrap` (`Initialize`, `Arg`, `CreateThinClientFleet`, `OnBeforeClientWorld`) |
| the simulation rate of networked worlds | `SessionOptions::hz` | `NetWorlds.TickRate` |

## Components

| Component | Where | What it holds |
|---|---|---|
| `NetServerInfo` | singleton of a hosted server | `name` (an interned string; C# `Name`), `port` its first link listens on |
| `NetListening` | singleton of a hosted server | `port`; it appears once a link accepts connections, the signal anything waiting for "the server is up" reads |
| `NetAdmission` | an entity with `NetEventSource`, one per new connection | `client_id` of the connect token and its `ticket` |
| `NetTicket` | a connection (C# `IComponent`, readable via `World.Read<NetTicket>` and queries even when the server brings the body itself and consumes `NetAdmission`), and inside `NetAdmission` | `account`, `character`, `claim` (which holder of the character the issuer counted, 0 for an issuer that does not count), `flags` (bit 0 a game master; bits 8 to 15 belong to the game: the engine never sets or reads them and keeps them unchanged on the connection and admission, `hosting.the_games_ticket_flag_bits_reach_its_admission_unchanged`): the claims sealed into the token's user data |
| `NetAccount` | a connection whose token carried claims | `account`, `character`, `game_master` |
| `NetActor` | a body (replicated) | `id` (an interned string: what persistence and logs know the body by; C# `Id`, `NetActor.Named(text)`), `kind` (`NetActorKind.Player` or `Npc`) |
| `NetPlayerPrefab` | singleton the game sets | `prefab`, the ghost prefab the default admission spawns for a connection |
| `NetJoin` | singleton of a joined client | none: it marks the world |

## A hosted server

`host` makes a server session a hosted one: replication requires approval from then on (nothing streams to a connection before `NetApproved`, chapter 27), the world gets `NetServerInfo`, and two systems join its simulation:

| System | Group | Order | What it does |
|---|---|---|---|
| `net.host.admission` | Input | right after `net.server.receive` | for each new connection an admission request (`NetAdmission` and `NetEventSource` naming the connection); `NetAccount` on the connection when its ticket is not empty; `NetListening` once a link listens |
| `net.host.admit` | LateSimulation | right before `net.server.send` | approves every request the game left and, when `NetPlayerPrefab` names a registered ghost prefab, spawns it owned by the connection, sets its `NetActor` (`player-<character>`, or `player-<client id>` for a guest) and makes it the connection's command target |

A game that decides itself consumes the requests in its own system (any group before LateSimulation): it adds `NetApproved` (and goes on with its own spawn) or `NetDisconnectRequest`, and destroys the request entity. The coast game's guest admission does exactly that. A refusal sets `NetDisconnectRequest::game_code`; C# `Sessions.Disconnect(server, connection, gameCode)` queues the same request. The joined client reads `NetConnection.game_code` when its state is `Disconnected`, so its reconnect policy can distinguish permanent refusals from kicks and restarts. Code 0 means unspecified, and every close replication makes itself carries 0 (a version refusal's details travel in the server's version, chapter 27, "Protocol version"); codes 1 to 15 are the engine's: a hosted server uses 1 to 11 (`ZoneRefusalCode`, chapter 33: 8 is `logged_in_elsewhere`, the close of a connection whose character logged in again, which a game shows as its take-over notice), and C# reads them as the enum `Jage.Components.ZoneRefusalCode` with the engine's names (compare the `ushort` code after a cast); a game's own codes are 16 to 23.

What a handler sees. A client is in game once the server's welcome arrives, before its admission is decided, and may send from then; the server holds every event of a connection without `NetApproved` and hands them to the game in the step after the approval (chapter 27, "Events and RPCs"). The rule for a game's own admission: approve in the step the body becomes the command target (set `NetCommandTarget.target` and add `NetApproved` together), and a handler then reads `world.Read<NetCommandTarget>(connection).target` as the sender's body for every event it reads, the first ones included; no game keeps its own list of early events (the coast game's native seed's `pendingNames` and its retry every step go). An event the admission itself needs before it approves, a start choice of nation, name and home port, is marked `[Event(..., Route = EventRoute.ClientToServer, Admission = true)]`: it reaches the admission while the connection is open, and the events sent before or beside it wait for the approval. A refusal drops what the connection held; none of it reaches the game. What a client may send before its body exists: any events, from its first step in game; the first 256 unmarked ones (64 KiB of values) wait for the approval and reach the game then, in order, and the ones past them are dropped and counted, with one Warning for the connection, which stays open, so a client that sends input events every frame while it waits loses those frames' events and nothing else; a game that needs every one waits for its body (`NetCommandTarget.target` on the server, its owned ghost on the client) before it sends. Marked events are read at once, at most 64 before the approval: a client answers each release announcement of its server with one `ClientRelease`, as the engine's own client does (`persist::answer_releases`), and a game's own marked event (a start choice) is sent once; one more closes the connection with `ProtocolError`. The server's settings set all three (`held_events`, `held_bytes`, `admission_events`, chapter 33; C# `ServerSettings.HeldEvents`, `HeldBytes`, `AdmissionEvents`).

Admission asks no service: the transport admitted the connection only with a token a token key of this server opened (chapter 25), so the token's claims are the account service's word. The account service seals them into the token's 256 bytes of user data, little endian: the account id at byte 0, the character id at byte 8, the flags at byte 16, the character's claim in the last four bytes (`write_ticket` writes them, `ticket_of` reads them). A token of the process's own issuer (a local host's guest) carries none: its ticket is empty, and a game can tell a guest from an account holder by that.

## A joined client

`join` marks a client session (`NetJoin`) and adds `net.host.join` (Input, right after `net.client.receive`): once the server welcomed the connection, and while it is connected, it adds `NetInGame` to the client's connection entity (a lost connection loses it, chapter 27; C# `Sessions.IsJoined` is true while the connection is in game and not `Disconnected` (through a server switch too), services test `sessions`), and while the connection has no live command target it points `NetCommandTarget` at the client's own player actor (`NetActor` of kind `Player` with `NetOwnedLocally`, never a ghost prefab). Before, a prefab carrying `NetOwnedLocally` became the command target, so the client streamed the prefab's empty input under the connection's target and the server applied it to the player's ship: the ship never set sail on the server, fired no broadside and kept its harbour peace, while the client's prediction sailed on. A joined client therefore needs no game code to start streaming and to send its inputs for its own body.

`Sessions.Join(world, endpoint, ticket)` joins and connects: without a ticket over the process's own token issuer, which a server of this process accepts (a local host over `udp://127.0.0.1:<port>` or the loopback); with a ticket, which is the account service's connect token as base64, over UDP to the server the token names. With an outgoing and an incoming `SimProfile` and a seed after the ticket the connection runs behind the network simulator, over a zone switch too (chapter 27, "C# surface"). A server in another process needs that token, or a join code of the local network (section "Local network games"). Calling `join` or `Sessions.Join` from a main-thread system of the joining client world defers adding `net.host.join` to the end of that step (the world's safe point, chapter 17) so existing systems keep stepping without rescheduling and `net.host.join` starts on the next step; calling `join` (or `host`) from a parallel chunk system or another thread while the simulation is stepping cannot be deferred safely and is refused with an Error naming the rule.

## Browser clients

`Session::listen(bind, error)` opens the UDP port and the listeners of `SessionOptions::web`, every port before the first one serves, so a refused one leaves none open; `listen_web` opens those listeners alone, and `web_endpoints()` names them. `net_listen` calls `listen` with the options of `net_server_options`, whose JSON takes a `web` object (`websocket`, `websocket_bind`, `webtransport`, `hosts`, `origins`, `proxies`, `certificate`, `certificate_key`). `Session::connect_web(endpoint, token, error)` is the client's side; the session carries `replication::join` as a UDP client's does.

```sh
jage serve . -- --server lobby --port 7800 --websocket 7801 --webtransport 7802 \
    --web-host play.example --web-origin https://play.example --cert chain.pem --cert-key key.pem
```

```csharp
Sessions.Join(client, "https://play.example:7802", ticket);   // WebTransport
Sessions.Join(client, "wss://play.example/jage", ticket);     // WebSocket, through the TLS proxy
```

The endpoints, the checks of names and origins and what each refusal answers are in chapter 25, "Browser clients". The log names each endpoint (`lobby listens for pages on https://play.example:7802/jage`).

- **The endpoint is explicit.** A ticket names the server's UDP address. `Sessions.Join` with a `wss://`, `ws://` or `https://` endpoint goes there, and with any other endpoint over UDP to the ticket's address. A desktop client can use a web endpoint too; for `https://` it needs the pin the log prints.
- **No secret in a page.** Without a ticket a web endpoint is refused, since only a holder of the token key can make one. A page opens no UDP socket, and a join over UDP says which endpoints a page takes.
- **Getting a ticket in a browser.** Serve the game's ticket requests from the page's own origin or configure the service to allow the page's origin, methods and headers through CORS (chapter 04, "Requests").
- **The TLS proxy.** It ends TLS for `wss://play.example/jage`, passes the upgrade to the WebSocket port and keeps the `Host` header. A proxy that rewrites `Host` to the server's inner address gets a 421. The WebSocket port has no TLS and listens on 127.0.0.1. A proxy on another machine needs `--websocket-bind` with the address of the inner network it reaches the server by, and `--web-proxy` with its own numeric address; keep that port off the public network. The proxy sets `X-Forwarded-For` to the player's address or appends the address to it (nginx: `proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;`) and never passes the player's own header on as it came: the limits of chapter 25 count by the last entry, so a header passed on lets one player count as many. With several proxies in a row (a CDN before nginx) the last entry is the address of the one before, and all its players share one limit: the proxy next to the server has to write the player's address there itself (nginx: `set_real_ip_from` with the addresses of the CDN). Without the header the log holds one Warning.
- **A trial on one machine.** A page of `http://127.0.0.1:<port>` counts as secure in browsers and may open `ws://127.0.0.1:<port>` and WebTransport, so list that origin.
- **Another server.** A server that hands a page over to another one (chapter 33, `ZoneHandover`) names the other's web endpoint beside the ticket. `NetWorlds.SwitchServer(client, handover.Endpoint, handover.Token, handover.tick)` goes there on the same connection, as over UDP. Without a web endpoint the switch is refused with an Error and the client keeps its server: a page opens no UDP socket.

The page itself needs the isolation headers of chapter 28, "Web".

Tests: `replication.web` `one_world_over_udp_websocket_and_webtransport` (a server on three links, a client over each, one digest of the resting sea on all four, and `switch_server` refused on a web session without a web endpoint), `a_web_client_switches_to_the_next_servers_web_endpoint` (over each kind, on the same connection), `a_refused_endpoint_or_list_says_why`, `a_refused_port_leaves_none_open` and `the_websocket_port_stays_on_this_machine`; `services.sessions` `a_hosted_server_takes_clients_over_websocket_and_webtransport` (the options from a command line, a ticketed join over each endpoint, a join without a ticket, a port that is no number, a server without a host list and a proxy that is no address); `web.join` with real pages (chapter 01, "Web").

## Local network games

`ServerSettings.Lan` makes `Sessions.Host` start a LAN host (chapter 25, "Links and hosts") in place of the plain UDP listener: the same server world with the same admission, whose tokens the LAN host seals. The settings reach `net_server_options` as the object `lan` with `name`, `join_code` and `discovery_port`. The name is cut to 64 bytes at a whole character. `Sessions.Host` refuses a `Lan` with `PublicAddresses`, a `JoinCode` or `DiscoveryPort` without `Lan`, a code that is not six digits and a port another program holds, each with an Error in the log and no port left open; `Sessions.HostLocal` refuses `Lan`, since it opens no port. A refusal never repeats the code, and no line of a host or a client names one.

- **The host's own player** joins as on every server of its process. It gets a token of the LAN host's own key, so nothing about whom the server admits changes.
- **A search** (`net_lan_search`) and **the asking of a join** (`Session::join_lan`) are background jobs. A search asks by broadcast and, on this computer, over the loopback address every half second; a host that answers both ways is listed once. Its list changes as answers come in, and C# copies it only then. A join asks the address for its beacon every 250 ms, for 12 s (one question more when the guest itself stood past that; `SessionOptions::lan_ask_ms`, `net::kLanAskMs`), then exchanges the code within 2 s. While the host says nothing each update runs one step of `net::LanAsker` as a job that ends at once, so an address without a host keeps no worker from the jobs that load. `Session::update` reads the answer and connects over UDP, or in the process when the server lives there.
- **The ends of a join** (`LanJoinState`): `WrongCode` when the host refused the digits, `NoAnswer` when no beacon came from the address in those 12 s or no connection followed, `OtherVersion` when a host of another protocol number answered or the server refused the game's version (`NetWorlds.VersionRefusalText`), `Full` when the beacon counts as many players as places or the server had none left, `Waits` when the beacon came and the host took no code at the moment, `Refused` when the game's admission said no, `Closed` for every other end, with the reason in `NetConnection.reason`. Each is one Warning in the log, which names the address. A join the game gives up (`NetWorlds.Disconnect`, another join or connect, the end of the world) reads `None` in the same call and logs nothing.
- **A host whose main thread stands**, while a level loads for example, keeps its guests: hosting with `Lan` turns `SessionOptions::answer_while_standing` on (chapter 25, "A peer that stands still"). A search lists it meanwhile and the code lets a guest in, from the moment `Sessions.Host` returned. The guest's connection is answered while the host stands as well, once the server world had its first update; before that update it waits 10 s for one.

## Joining again

A client world whose connection reads `Disconnected` joins again in place: `Sessions.Join(world, endpoint, ticket)` (every `Session::connect` below it) connects the same world with the new ticket. The connection entity stays the same entity; the replication forgets everything of the old server first (`ClientReplication::begin_rejoin`, chapter 27 "Switching servers": the switch's reset without stand-ins): every ghost, stand-in, predicted spawn, input history, baseline and layer, the tick clock, the `NetDisconnectRequest` the game may have left on the connection entity (which closed the new connection at once before), and the connection's `NetConnectionId` and `NetInGame`. The `Disconnected` event carries the old close's `reason` and `game_code`; `NetConnection` keeps both until the new welcome, so in the step that lists the event they are on the connection too unless that step's receive already read the welcome. So `Sessions.IsJoined` reads false from the `Join` until the new server's welcome adds `NetConnectionId` again and `net.host.join` puts the connection in game (before, the id stayed with value 0 and the client read as joined during the handshake); `NetWorlds.ConnectionEvents` lists `Connecting` in the step after the `Join` (never at once, see below) and `Connected` in the step that reads the welcome. `net.host.join` points the command target at the new own body once its ghost arrives. Everything that is no ghost stays: the game's entities, its UI, `NetJoin`.

Which state refuses a `Join`: a world whose connection is still connecting (its handshake runs), connected or closing gets false and one Error, `replication: the connect of <world> was refused: its connection is still connecting` (`connected`, `closing`), and nothing changes, the world's network clock included; a game that wants another server while connected switches (`NetWorlds.SwitchServer`) or disconnects first. A close the transport saw that no update read yet (a server gone a moment ago, a failed handshake, the world's own `Disconnect` finished in this frame) does not refuse: the `Join` reads it first, as the next update would (`ClientReplication::read_close`: everything that arrived up to the close, in order, read as a step's receive reads it), so `NetWorlds.ConnectionEvents` lists `Disconnected` with its reason and game code and then `Connecting`. Both are listed by the next step's receive only, never in the step that runs, so every system reads each exactly once, in the step after the `Join` (chapter 27, "Connection events and disconnect reasons"); what the old server sent before its close reaches that step the same way: its typed events are in that step's received events, marked as the earlier connection's (`ReceivedEvent::earlier_connection`, C# `NetEvents.Received<T>(world, index, out value, out connection, out earlierConnection)`, ABI `net_received_earlier`; the engine's own readers skip marked events: `zone_refusal` (so `watch_join` and the player's follower), `follow_handovers`, `follow_live_edits`, `answer_releases` and the CSG operations, so the old server's handover, refusal, edit, release or operation never acts on the new connection), and its event components are entities for that step alone, made by its receive and destroyed by the next. `NetWorlds.SwitchServer` reads such a close the same way and is then a rejoin. A player who joins in the first frame after a loss or after its own disconnect is therefore never refused for the timing (before, that `Join` was refused with `its loss is not read yet: update the world once`, and a game that did not retry stayed disconnected). That text remains only as a guard: a transport that reads `Disconnected` with no close left to read, which no engine path produces; the `Join` then gets false and one Error with it. The token, the socket and the loopback server are checked before the close is read, so a refused `Join` changes nothing (`hosting.a_refused_net_connect_leaves_an_unread_close_unread`). Before that, a `Join` on a live world replaced its connection silently, and one in that moment dropped the `Disconnected` event the game never saw.

What a game reads at the loss: `NetWorlds.ConnectionEvents(world)` in the step of the loss lists `Disconnected` with its `NetDisconnectReason`; `NetConnection` on the event's connection entity keeps `state` until the next connect and `reason` and `game_code` until the next welcome; the event carries `reason` and `game_code` too (C# `NetConnectionEvent.Reason`, `GameCode`). A reference to a ghost dies at the loss, the own body's included (every ghost is despawned), in the events and event components a `Join` carries from the old server too (a dead entity or none, never one of the new server's): re-find the body after a rejoin by its `NetActor.Id`, which the server keeps per character (`player-42`).

The rules a game's reconnect follows:

- One attempt is in flight at a time: a `Join` while one connects is refused. A server that does not answer ends the attempt with `ConnectFailed` after the token's timeout (10 s for the engine's tickets, the account service's for its own), `TokenExpired` when the token ran out first; a server that went away without a close reads `Timeout` after the silence timeout the token's issuer set, which the client cannot change.
- A code from 1 to 7 is the server's refusal and stays until its cause changes (chapter 33): retry it only after the cause changed or with back-off, since a server refuses again within about 2.5 s (the refusal event, then the close). Code 8 (`logged_in_elsewhere`) means the same character logged in on another connection: a game never rejoins on it, or two clients of one account would close each other in turn for ever. Code 12 (`moved_elsewhere`) means that another server holds the character: a rejoin with the old token finds nothing here, a new login gets a token of the server that holds it.
- `Join` without a ticket asks `Sessions.TicketSource` on the calling thread. A source that fetches a new ticket over HTTP blocks there, so a game rejoins from where a blocking call is allowed, or fetches the ticket on a worker and joins with it.
- The world's network time carries on across a rejoin and never goes back (`WorldClock`, chapter 27 "Time"); the interpolation tick reads 0 until the new server's first snapshot and then that server's tick, lower after a restart: a rejoin starts a new tick timeline at the `Connecting` event, and a game compares no tick across it.
- Events made while `Disconnected` are refused: `send` returns false, and the event entities the game created then (`NetEventTarget`) are destroyed when the rejoin starts, so the next server never gets them (`hosting.an_event_entity_made_while_disconnected_never_reaches_the_next_server`); an event made while the rejoin connects waits for the welcome. Events sent after the new welcome and before the admission wait on the server and reach the game with the restored body as the command target (chapter 27, "Events and RPCs").

On the server the old connection's body is despawned (chapter 33), or lingers (`ServerSettings.Linger`) and is taken back when the rejoin reaches the same server in time; a new server makes a new body, where the game's own save says. A body's record holds the root entity's components alone (a child entity's state is not saved; restoring spawns a fresh prefab subtree and applies the record to the root). Run-time cost: nothing per frame; a connect reads three states; a rejoin's reset walks the old server's lists once (no ghost is left after the loss).

## Private co-op admission

Use `Sessions.HostLocal(server, settings)` with a unique nonnumeric name for a named loopback listener. Join the local player through `Sessions.Join(client, "loopback:" + settings.Name)`. The host can add a relay with `NetRelay.Listen` (chapter 27). Keep public IP addresses empty for this mode. Give a validated member its 30 second token only over the authenticated provider connection. Its account claim and client id are the verified peer id. A ticket failure, timeout or departure revokes access on both routes. A host may advertise its direct UDP endpoint in the lobby after binding it (chapter 27). That exposes its IP to readers of the lobby data. Leave it empty for relay only. Never put the grant, ticket or issuer key in lobby metadata, command arguments or logs.

## Tickets

A ticket is a connect token with claims, as base64: what `Sessions.Join` takes. In production the game's account service issues them after login and the entitlement check; a game process issues its own with `Sessions.IssueTicket(endpoint, claims, expireSeconds = 300)` (1 to 3600 s, `kMaxTokenExpireSeconds`, the account service's cap: a ticket that leaks stays usable for an hour at most, and a longer request is refused with an Error that names the cap, never shortened): a development identity (a dev client that plays as account 7, character 42 without an account service) or a game's own login service process. `endpoint` is the server's `udp://host:port`, `claims` a `NetTicket` (`new NetTicket { account = 7, character = 42, flags = NetTicket.GameMasterFlag }`), and the token is sealed with the key this process holds, the same the servers read: `JAGE_TOKEN_KEY` (64 hex digits) under `JAGE_TOKEN_KEY_ID` (0 to 254, `kDefaultTokenKeyId` 1 when unset; 255 is the process's own issuer), for the engine's protocol id (`kDefaultProtocolId`, never a constant of the game). `Sessions.IssueTicket(endpoint, claims, key, keyId, expireSeconds)` seals with a 32-byte key the caller holds under its key id instead (a login service that reads its key from its own secret store, or one that rotates keys). Without a key, with a key that is not 64 hex digits or 32 bytes, with a key id of 255 or an endpoint that is no `udp://host:port`, it returns null and logs an Error that names the reason (`no connect token issued: this process holds no token key (JAGE_TOKEN_KEY is not set)`); it never returns an empty or guest token. The ABI row is `net_issue_token` (chapter 22). A client is in game once its server welcomed it; the server's `NetAccount` appears at its next step, when admission reads the claims. A dev client's one call:

Account login authenticates the user. Once a server is selected, the account service issues a ticket with the destination protocol ID. Configure the issuer and the server with the same ID. A client checks that ID before it sends a packet or gives up a live connection for another server. On an immediate join failure check `NetWorlds.VersionStatus(client)` before retrying. A later replication refusal uses the same status (chapter 27).

```csharp
if (Sessions.IssueTicket(endpoint, new NetTicket { account = account, character = character }) is { } ticket) Sessions.Join(client, endpoint, ticket);
```

A shipped client must not hold the token key: whoever holds it can issue any account's ticket, a game master's included. The key belongs to the servers, the account service and a game's own login service, which hands a client its ticket over HTTPS. The engine checks the one case it can tell: `IssueTicket` with the process's key refuses in a shipped windowed client (not a development run, `Application.IsDebugBuild` false, which a built player takes from its signed manifest; no dedicated server; not headless, `IsBatchMode` false; not the editor) with the Error `IssueTicket: a shipped client holds no token key and issues no tickets; join with a ticket your service issued, or issue it in a server's process (--server) or a login service's, which runs with --batch-mode or JAGE_BATCH=1`. A dedicated server issues without another switch: `jage serve`, a built player's `--server` and a server build (the process role `Server`, chapter 04, "Role folders"). A release process that says it is headless (a login service, and a build of the server profile, which knows it without the engine services: chapter 22, "The process's own answers") and every development run (`jage play`, the editor, a development build) issue too, and so does the overload with a key the caller holds, in every process. A client that hosts others (`--role host`) is a shipped client. No script sets any of the four facts. Someone who starts a shipped client with `--server` or `--batch-mode` opens the check and gains nothing: the process shows no window and still holds no key, since `JAGE_TOKEN_KEY` is not on a player's machine. The check cannot keep a key out of a binary: it makes the development identity fail on a release client's first run instead of shipping, and the game's packaging keeps the key off players' machines.

A ticket the server cannot open is refused without an answer (chapter 25, "Connect tokens"): the server logs a Warning that names the reason and the key id (`net: refused the connection request of 127.0.0.1:55286: its token of key id 1 does not open with this server's key 1 (sealed with another key)`, `its token's key id 9 is none of this server's (1 255)`, expired, another protocol id), at most one line per kind every 10 s. The client's connection ends after the token's timeout (10 s) with `NetConnection.state` `Disconnected` and `reason` `ConnectFailed` (`TokenExpired` when the token ran out first), which a game reads and logs, and replication logs a Warning itself: `no server of the connect token answered: a server drops a token it cannot open (another key or key id, another protocol id, expired) unanswered, and its log names which; 10 handshake datagrams of this client left this machine for local:2` (the loopback case of `replication.disconnect`; over UDP the address is the server's). The line names the cause on this machine instead when there is one (chapter 25, "Why a connect failed"): `no connection request of this client left this machine: ...; the token and the server were never reached` when every send failed here (no route, the network down, a permission, a full buffer, with the system's text and number, and on macOS and iOS the Local Network hint), and `the server <address> is unreachable: ...` when the system reported the server's host or port as not there. `jage net token --account <n> --character <n> [--game-master]` issues the same tickets from the command line (chapter 25).

## Who hosts a server world

`ServerSettings.Provider` names who runs a server world that `Sessions.Host` hosts (chapter 33, "Hosted server: engine reference"). `null`, the value of a new `ServerSettings`, is the open server, for a game that hosts its own players: bodies that linger, a streamed world saved in the game's own store, content patches, a clean end. An engine module can bring a provider with a settings class of its own (section "Hosted server settings"). A server world C# creates admits an account service's connect tokens when the process's environment holds its token key (`JAGE_TOKEN_KEY`, 64 hex digits, and `JAGE_TOKEN_KEY_ID`).

`Sessions.TicketSource` is where `Join` asks for a ticket when the game gives none: a function that gives the ticket for an endpoint, or the reason why there is none, which ends the join. It is null until a game with a login of its own, or a module, sets it, and `Join` then uses the process's own issuer.

## Hosted server settings

Set the per-client receive limits with `CommandRate`, `UnreliableRate`, `ReliableRate`, `ReliableBurst` and `MaxEventsPerTick` on `ServerSettings`. See chapter 27, "Limits", for flags, defaults and required message credit.

Set `ServerSettings.AwaySeconds` or pass `--away-seconds <s>` to choose how long the server keeps the place of a player whose phone put the game in the background, 1 to 60 seconds. Zero selects 20 seconds, and 60 where a player hosts the game himself. The time counts for players the server let in; anyone else has the ten seconds of a silent connection (chapter 27, "Connection events and disconnect reasons").

Set `ServerSettings.PublicAddresses` to the numeric endpoints that may appear in a connect token for this server. Repeat `--public 192.0.2.1:7911 --public [2001:db8::1]:7911` for aliases. A missing list leaves the check off and writes one Info at host attach. An invalid entry fails the host. A token for another server gets no reply and takes no slot (chapter 25).

Use `ServerSettings.BandwidthKbps` or `--bandwidth-kbps <n>` to bound the combined snapshot and event traffic per client in decimal kilobits per second. Zero leaves it unbounded. Size the budget for the send rate and payload as in chapter 25.

Set `ServerSettings.MaxClients` or pass `--max-clients <n>` after the game separator to reserve transport slots before listening. Zero selects 64. Values from 1 to 65535 include pending admissions. A player who logs in again while their older connection still counts gets in above the limit, and the server ends the older one (chapter 25, "Connect tokens"). `Sessions.Host` refuses invalid values with an Error.

`ServerSettings` (`Name`, `Port`, by default `Sessions.DefaultPort`, 7800) are how a server world is hosted. `Sessions.Host(world, settings)` hosts a server world and listens on UDP at the port (0 picks one); `ServerSettings.Next` is taken by the next server world `NetWorlds` creates, which is hosted with it, so a game sets the settings and then creates its worlds as usual. `ServerSettings.FromArguments()` reads a dedicated server's command line, the game's words after the player's `--` alone (section "The session bootstrap"): `--server <name> [--port <n>]` and the settings of chapter 33.

What `FromArguments` answers depends on the options of the line:

| Line | Answer |
|---|---|
| `--server <name>` with options every hosted server has | a `ServerSettings`: the open server |
| `--server <name>` with an option of a module's provider | the module's settings class |
| an option after `--` nobody knows | settings that `Sessions.Host` refuses; the log names the option |

A mistyped option never starts a server that lacks what it asked for. Nor does a value nobody can read. The log names the option, or the setting and its range, and these are refused:

- an option without its value or with an empty one (`--project`, `--world ""`, `--server` without a name after `--`);
- a number that is none, `nan`, or a `--spawn` that is not three numbers;
- a 0 where 0 in the settings class means the engine's default (`--arrival-wait`, `--release-wait`, `--content-retry`, the held and admission limits);
- a number outside the server's range (`--linger 7200`, `--held-bytes 512`).

The settings are checked before the world listens. What only the world can answer, a project that does not open for example, is refused after it, and the listener ends with the world: destroy it then. `SessionBootstrap` ends the process of a refused server with an error code. `Number`, `Text` and `Refuse` of `ServerSettings` give a module's own options the same; they are protected, so the module's `ServerOptions` class stands inside its settings class. A game names the options it reads itself before it asks for the settings:

```csharp
ServerSettings.GameOptions.Add("--season");
ServerSettings.Next = ServerSettings.FromArguments();
```

An engine module brings its own options with a `ServerOptions` in `ServerSettings.Parsers`: `Names` lists them, and `Read(args)` answers its settings class, or null when the line asks for none of it. The class derives from `ServerSettings`, sets `Provider`, writes its fields in `Write` under their names in the engine, and names in `Problem` what keeps the server from being hosted. A line with the options of two modules is refused. When two games of one process brought the same module, the newest copy reads the line, for the game that asks last. The module's assembly says `[assembly: EngineModule(typeof(SeaModule))]`, and the entry of every game that references it calls `SeaModule.Register()` before the game's `Setup`, which adds the parser and where login tickets come from (chapter 22). Registering belongs there, or in the game's own `Setup`, and never in a C# module initializer: .NET runs that once for an assembly, so after a refused reload, where the old code enters again, the parser would be missing. Without the module nobody knows its options: `ServerSettings.FromArguments` names them in a warning when a process without a window has no `--server` and neither `--connect` nor `--thin-clients` on its line, and the host is refused when it has one. In a dedicated server (`jage serve`, a built player's `--server`, a server build) the warning comes without an unknown option too: the line names no server, and the warning shows how the name is written.

## The session bootstrap

`SessionBootstrap` is a `NetBootstrap` (chapter 27) with the process roles of a networked game. Its `Initialize`:

- `--thin-clients <n> [--connect <endpoint>]`: n thin client worlds, each joined to the endpoint (`CreateThinClientFleet`, which a game overrides to give each its ticket);
- `--server <name> [--port <n>]`: one hosted server world, a dedicated server; when it is refused the process quits with code 1 and `Initialize` throws, so no game runs on without its server;
- a dedicated server whose line names no server and has no `--connect`: no world, and the warning of `ServerSettings.FromArguments`. The process runs on, since a game may host its server from code, now or when a matchmaker asks for it; a game that needs a name on the line ends itself with `Application.Quit(1)`;
- a shipped player (neither batch mode nor the editor): `OnBeforeClientWorld`, then one client world the game's login joins;
- otherwise nothing beyond the host's own world.

A game derives its bootstrap from it, handles its own roles and calls `base.Initialize` for these. `SessionBootstrap.Arg(name)` returns the value after one of the game's own options: the words after the player's `--` when the command line has one (`Application.CommandLineArgs` is the whole line, the program and the player's options first), every word of a list without one, and never a word that starts with `--` as a value. So `<Name> --server -- --server harbour` (a built dedicated server, chapter 26 "Headless") hosts the server `harbour`; before, the player's own `--server` was read first and the server was named `--`. `SessionBootstrap.Flag(name)` answers whether a flag is one of those words (`--night`). Test: `RunnerPassingGameArguments` in `scripting.test_runner`. The coast game's bootstrap starts a local host for editor and player play: `ServerSettings.Next` with its port, a server and a client world, the client joined over UDP as a guest.

## Presentation of client worlds

A client session runs its world's `Presentation` group once per update, after the steps (chapter 17, `Simulation::present`): the presentation systems of a networked game (its camera, sea and UI) run in its client world. A server and a thin client present nothing.

## A hosted game project

Run the server twice with the same store to continue the game. The first run saves a crate and a score in one batch. The second finds the crate at its saved position, moves it and commits the world with the new score. The server captures on the main thread and quits when the worker finishes the commit. This is the restart check of `player.hosted_game`.

```sh
jage scene generate streamed --world 12x1 --cell 64 --distribution 4,4,4,4 --entities 45 --colliders 2,2,2,2 --collider-total 23 --terrain 17
jage serve tests/hosted-game -- --server coop --port 0 --project streamed --world world --spawn 96,75,32 --save-world save
jage serve tests/hosted-game -- --server coop --port 0 --project streamed --world world --spawn 96,75,32 --save-world save
```

`tests/hosted-game` is a game project of about 300 lines of C# in the shape of a networked game on the engine: a component with `[Replicated]` fields on the player prefab, a client-to-server event, a server system that names each body after its captain's hail and trades once for a new one, and a client system that reads the ghosts it holds. The client holds its ship's helm, an input component (`HostedGame.Helm`, registered with `NetInputs.Register`, its owned ship an automatic command target) at a steady turn and full throttle every tick, so a joined client sends a command each tick; without `--expect` a client plays until `--seconds` and leaves with exit code 0, with `--helm-after <ticks>` its ship takes inputs only that many ticks of its world after joining (the client's ship gets its `HostedGame.Helm` then, so no command carries an input before), and `--frame-rate <fps>` sets `Quality.VSyncCount` to 0 and `Application.TargetFrameRate` (the acceptance runs of chapter 27, "Frame summary of a client"). The dedicated server and the client are the same project under two commands:

```sh
jage serve <project> -- --server harbour --port 7800
jage play <project> --offscreen -- --connect udp://127.0.0.1:7800 --name Anne --account-id 1 --character-id 11 --expect Anne,Bart
```

What follows `--` is the game's own command line (`ServerSettings.FromArguments`, `SessionBootstrap.Arg`); `--connect` is no option of `jage play` and before `--` ends it with exit code 2. Both processes take the token key from `JAGE_TOKEN_KEY` and `JAGE_TOKEN_KEY_ID`: the client issues its own development connect token with it (`Sessions.IssueTicket(endpoint, new NetTicket { account, character })`, chapter 25) and the server admits it as it admits an account service's. A shipped client holds no token key and refuses to issue one, so a built client of a real game joins with its account service's ticket. SIGTERM ends the server with exit code 0 (chapter 33). Each client quits with 0 once it has seen every captain of `--expect` trade, and with 1 after `--seconds` (120 by default) otherwise.

## Tests

- `services.sessions` `a_lost_connection_reads_its_reason_and_a_second_join_ends_in_game` (`SessionsRejoin`): a hosted server admits account 5, character 42 over UDP with a ticket from `Sessions.IssueTicket`, and `NetWorlds.Destroy` ends it; the client is updated until its connection reads `Disconnected` (the wait watches that state, bounded at 30 s) and its connection event names the reason, `ServerShutdown`; a second server on the same port, a `Join` with a fresh ticket lists nothing at once and `Connecting` in the next step only, while `NetConnection` still reads the old close's `ServerShutdown`, the client is not joined at any update before the welcome, which clears that reason and code, then in game on the same connection entity with a `NetConnectionId` again, its command target `player-42`, one actor (no ghost of the first server), and the network time went on without a step back or a stall: from the server's end to the new body the client's simulation, which steps on the session's network time (`WorldClock`), never stood still for more than 2 updates and is within 2 steps of the network clock (a session time that went back or stood still shows as steps not made; with the clock switch shifted 5 s back it stood still for about 150 updates). Every wait watches its condition under the 60 s network budget. `a_join_on_a_world_still_connected_is_refused_and_names_its_state` (`SessionsJoinTwice`): a second `Join` while joined is false with the Error `the connect of twice client was refused: its connection is still connected`, and the client stays in game.
- `replication.hosting` `a_client_that_closed_itself_joins_again_and_stays_connected`: a client closes through `NetDisconnectRequest`, connects again over UDP and keeps the new connection with its own body (the request left on the entity closed it at once before). `a_connect_after_a_failed_connect_not_read_yet_lists_its_disconnected_event_then_connecting`: a connect while the handshake runs is refused with `its connection is still connecting`; the connect to an address nobody serves then fails in the transport alone (`update_transport`), and the next `connect` reads that close and connects, listing nothing at once and `Disconnected` `ConnectFailed` and then `Connecting` in the next step (before, it was refused until an update read the close; before that, it cleared the event). `a_client_joins_again_in_the_frame_its_own_close_finished_and_loses_no_event`: a client in game is refused with `still connected`, after `disconnect` with `still closing`, and once its transport finished the close with no update between, `connect_udp` connects, lists neither event at once, a system of its next step reads `Disconnected` `Requested` and then `Connecting`, and the new connection reaches the game with neither listed again. `a_join_between_steps_after_an_unread_close_lists_both_events_to_the_next_steps_systems_with_the_game_code`: the server closes the client with game code 0x2b7, the client's transport finishes the close with no update between, `connect_udp` connects and lists nothing at once, `NetConnection` keeps the code after the `Join`; stepped alone (no welcome can arrive), a system of the client's next step reads `Disconnected` `ClosedByPeer` with that code on the event and on `NetConnection` (state `Connecting`), then `Connecting`, and no later step lists either again; the welcome clears the code on `NetConnection`. `a_switch_after_an_unread_close_lists_its_disconnected_event_and_rejoins_without_stand_ins`: the same close, then `switch_server` makes no stand-in, its next step lists `Disconnected` with the code and `Connecting`, each once, and it reaches the game. `an_in_step_switch_lists_connecting_once_to_a_system_before_and_one_after_its_caller`: a step system switches the client in game (as `follow_handovers` does), and a system ordered before it and one after it each read `Connecting` once. `a_close_read_between_two_steps_leaves_the_event_before_it_unmarked_without_a_join`: an update without a step reads an event and the close behind it, nobody joins, and the next step reads the event once, not marked. `a_join_between_steps_gives_the_closes_typed_event_and_event_component_to_the_next_steps_systems_once`: the server sends a typed event and an event component before its close; after the `Join` between steps no event component is out, and a system of the next step reads the typed event (marked `earlier_connection`) and the event component with its value and source, each in that step only. Its event component names the client's body on the old server, and its entity field reads that body, dead after the close, or nothing, never a live entity. Of the engine's own readers `csg.net` `an_earlier_servers_operation_after_a_rejoin_leaves_the_new_body_unchanged` checks the CSG operations; `replication.hosting` `a_join_in_a_step_keeps_the_received_list_a_system_holds` has a step system hold the step's received list across its own `Join`, which reads the close and the 200 events the server sent just before it, and the list is the same after it; the steps after it read 101 to 201 `HoldNotice` events, the last marked `earlier_connection`. `services.disconnect` `the_earlier_servers_event_reaches_csharp_marked_after_a_join`: a paused C# client's transport reads the server's event and close, the `Join` reads both, and `NetEvents.Received` gives the event once with `earlierConnection`. `an_in_step_join_that_reads_a_close_lists_its_events_to_the_next_step_only`: a step system lets the server's transport close the client, the client's transport finish it and then joins, so its `Join` reads the close inside the step; a system after it in that step reads neither event, the next step lists `Disconnected` with the server's code and `Connecting`, each once. `a_refused_net_connect_leaves_an_unread_close_unread`: after a failed connect no receive read, `net_connect` to `loopback` without a loopback server returns 0, the connection still reads `Connecting`, and the next update lists `Disconnected` `ConnectFailed` once.
- `replication.disconnect` and `services.disconnect`: a host sends a full 16-bit game code to the joined client, including C# `Sessions.Disconnect` and the generated component fields, over in-process links. `replication.disconnect` `a_client_whose_requests_never_left_names_the_local_failure_not_the_server`: a link that fails every send with no route, the network down, a permission and a full buffer in turn; each connect ends with one Warning naming the local cause and the system's text, never a server that did not answer (`connect_attempt()`: nothing sent, every send failed, cause `LocalSend`). `a_client_whose_server_is_unreachable_names_it`: a loopback client whose token names an address no link of its hub has ends with `the server local:2 is unreachable: no loopback link has the address local:2`. `a_silent_servers_line_says_the_requests_left_this_machine`: a loopback server link that never reads gets the requests, and the no-server line says how many left this machine for it and names no local failure.

- `replication.hosting`: a hosted server over UDP signals that it listens and names itself and its port; a guest of the local issuer and an account holder (account 7, character 42, a game master) join; the default admission approves both and spawns each its player prefab, whose name hashes with the top bit set (the regression of the ad hoc mark, chapter 27); each joined client is in game, holds both players, steers its own and presents once per update; only the account holder's connection carries `NetAccount`.
- `player.hosted_game` (`engine/player/tests/hosted_game.py`): the project of "A hosted game project" copied into the build tree three times, under a name each, every process with a home of its own below the output folder (`HOME`, the XDG folders, `APPDATA` and `LOCALAPPDATA`), so each has a player log of its own on every platform, and one user cache below it for all of them (`JAGE_USER_CACHE_DIR`), so the shaders a cold start compiles are compiled once: the device probe, a one-frame `jage play --offscreen` of the first client's project, compiles them into it (121 to 139 s, 131 s on average, under AddressSanitizer on lavapipe on the Linux test server, 5 s with the cache filled) and is bounded by the run's deadline as the builds are, and every later client starts with them, the server's code built with `--server`; the project names its assembly itself (`source/HostedGame.csproj`), so the three copies compile one game's code and their protocol versions carry one `code` (chapter 27, "Protocol version"): a project file written from each copy's name would give each its own assembly name, and the server would refuse the clients. A `jage serve` on a game port the system picks, read from its log; two `jage play --offscreen` clients, the second started once the first is in game; both bodies trade; SIGTERM (`CTRL_BREAK` on Windows) ends the server, whose log names the end and whose exit code is 0. A server started with an option nobody knows and one with a value outside its range each end with an error code and name the option. Each client reads the other's `NetActor.Id` (`player-12` on Anne's client, `player-11` on Bart's), which reaches another process with the ghost's snapshot (chapter 27, "Snapshots"). The first client runs with `--frame-summary --frame-times <csv>`: its `frame times:` line counts more than 0 frames, its `steps per frame:` line follows, and the file holds a row per frame (chapter 26, "Frame summary"). The second client runs with `--fixed-hz 60`, its server in another process, so its network time follows the real clock (chapter 27, "Time"): on both clients the other captain's name never returns to empty once it was seen, and each logs that its interpolation tick went back 0 times. Every wait is for a log line or an exit, bounded at 120 s and by the run's deadline of 1000 s, below the ctest TIMEOUT of 1200 s, so the script ends and cleans up before ctest would kill it; every child, the builds among them, is killed with what it started on any exit, an exception, SIGTERM and SIGHUP included (a process group of its own on POSIX; on Windows `taskkill /T /F`, the tree, since a `jage script build` or a `jage play` that compiles runs `dotnet build`, whose MSBuild and compiler processes are its children; build servers stay off, `-nodeReuse:false` and `UseSharedCompilation=false`, so none outlives it), and no port is fixed, so parallel tests and other processes on the runner cannot take it. Each project's name carries a tag of the build tree's output folder (`HostedGameServer3fa2b1c0`), and every log is below that folder, so two build trees on one runner (the nightly's clang-cl and MSVC jobs) never share a player log and the run leaves nothing in the runner user's profile.
- `services.sessions`: the C# surface: `ServerSettings.Next` hosts the next server world on a port the system picked, `NetListening` matches `NetServerInfo`, `Sessions.Join` admits a client that ends in game steering its player, and `Query.CollectEntities` over a component a disabled prefab also holds returns the enabled entities only, as `EntityCount` counts them. `a_ticket_issued_in_csharp_carries_its_claims_and_a_refused_one_is_not_silent`: with a key generated by the test in `JAGE_TOKEN_KEY`, `Sessions.IssueTicket` issues a ticket for account 7, character 42 with the game master flag, the hosted server admits it over UDP and its `NetAccount` holds 7, 42 and the flag; tickets sealed with another key and under the unknown key id 9 end `Disconnected` with `ConnectFailed`, the server logs both reasons and the client its Warning; a 16-byte key, an expiry of 3601 s, the loopback endpoint and a process without a key give null with their Errors. Its waits watch the state they wait for (the server's `NetAccount`, both refusal lines in the server's log, both clients `Disconnected`) under the tree's 60 s network budget (chapter 02), so a fast run ends as early as before, and a client whose handshake a stalled loopback held past the token's timeout tries again with a new ticket. `a_shipped_client_refuses_to_issue_with_the_process_key`: with neither a development run nor batch mode `IssueTicket` with the process's key gives null and its Error (in an engine built with `NDEBUG`; a debug engine build is a development run), a caller's key still issues, and a headless release run and a development run issue. `a_dedicated_server_whose_line_names_no_server_makes_no_client_and_says_how_to_write_it`: `SessionBootstrap.Initialize` in the role Server without batch mode makes no world and warns once, with the misspelled option by name; with `--connect`, and in a window, it makes the client world and says nothing. `the_issue_row_seals_the_claims_under_the_engines_protocol_id`: `net_issue_token` with a given key and key id 3 opens to the claims, the engine's protocol id and a 60 s expiry, and refuses key id 255 and an expiry of 3601 s. What it does not prove: two processes with two environments; the coast game's native spike proves that with this member (a server under `jage serve`, two clients under `jage play`, each issuing its own ticket from the shared key).
- `services.sessions`, the local network (`tests/services/Lan.cs`), without a token key and on ports the system picked: `a_lan_host_is_found_by_name_and_joined_with_its_code` (host, search, join, the player steers, the host's own player without a code), `a_join_by_code_that_ends_says_why_and_logs_no_code` (wrong code, no answer, full), `the_code_of_a_running_lan_host_may_change`, `a_search_and_a_join_by_code_run_beside_the_frames` (more than 20 frames during each, no counted wait on the frame thread; the join asks on for 3 s and ends in the call that gives it up), `a_lan_host_whose_main_thread_stands_keeps_its_guest` (the host makes no frame for 3 s after it listens and the guest is let in, then 30 s of the guest's clock, the guest a session over UDP), `the_lan_words_of_a_games_command_line_reach_its_settings`. `replication.hosting` `a_lan_session_is_joined_by_its_code_and_a_join_that_ends_says_why` covers every state over UDP, another protocol number and a taken port among them, `a_lan_host_that_listens_late_and_stands_lets_its_guest_in` a guest who asks 2 s before the host listens, a host without an update for 3 s after that, a join given up and a host that ends while it is asked, and `net.lan` the answers of `lan_ask` and `lan_search`. `cli.templates` runs two processes of `coop` (chapter 39, "Template coop").
- `services.sessions` `the_open_server_saves_its_streamed_world_with_the_games_own_commit` also holds the command line (a line with an option of the test's own provider `sea` gives its settings class, `--server` alone a `ServerSettings`, a mistyped option refuses the host by name while an option of `GameOptions` does not, two parsers of one provider read the line once, two providers' options are refused), a service nobody registered and a `TicketSource` that has no ticket. `schema.declare` holds the types and systems `jage csharp --module` writes.
- `replication.hosting`, the held events of a hosted server (chapter 27, "Tests and acceptance"): the first event a client sends in game finds its body, held events arrive in order the step after the approval, a refused connection delivers none, a client that sends past 256 events or 64 KiB before its approval stays connected and gets its first 256 events delivered, one past the bound on marked events (set to 64 there) is closed.
- `scripting.test_runner` `RunnerPassingAdmissionEvents` (`tests/testrunner/AdmissionEventsFixture.cs`): a hosted server whose C# admission system takes each request and approves in the step it reads the client's start choice (`[Event(Admission = true)]`); the client sends an unmarked greeting first and the start choice behind it. The start choice is read while the connection is not approved and the approval falls in that step; the greeting is read once, in the next step, approved. Without the hold the greeting arrives in the start choice's step unapproved; without the mark the start choice waits behind the approval it decides and nothing is admitted.
- `replication.hosting` `the_environment_token_key_defaults_to_the_key_id_the_cli_seals_under`: no key is unset, a key reads under key id 1, a named id is taken, 255 and a key that is not hex are invalid.
- `replication.hosting` `a_join_from_a_system_of_the_joining_world_keeps_stepping_and_reaches_in_game`, `a_join_from_a_parallel_chunk_system_is_refused_with_an_error`, and `services.sessions` `a_client_setup_system_can_call_sessions_join_and_reach_in_game`: a client world's Setup system (in `Simulation` or `Input`, and in C# via `Sessions.Join`) joins during its own step, keeps stepping, reaches `NetInGame`, and steers its own player actor; a join from a parallel chunk system is refused with an Error naming the rule while the world keeps stepping.

## The coast game on hosting

Measured 2026-10-28, the coast game at `develop` ba57336a, run with `jage play` (chapter 26, "the coast game"): the bootstrap hosts the local server under its own local name (on the port the game's own `--port` names), the client joins as a guest and the coast game's admission admits it, the server spawns the chosen captain's flagship, the client's ship input reaches the server ship (it sets sail, leaves harbour peace and fires its broadsides), the server's NPC fleets set out, and a game master's commands from the local captain (`Application.IsDebugBuild` is true in `jage play`) spawn a pirate fleet that hunts the flagship and boards it.

The three stops of the first run (2026-10-28) are gone: a behaviour attached to a disabled entity waits with `Awake` and `OnEnable` until the entity is enabled (chapter 22, "Behaviours"); `VisualCatalog`'s material fields deserialise from their asset ids; the content is converted at the code's revision. Two later ones were the engine's: a singleton query counted the disabled wind ghost prefab, so the wind was never made; and a client marked every ship ghost as its own, because the code-built ship prefab carries `NetOwnedLocally` (Unity's enableable `GhostOwnerIsLocal`), and its join pointed the connection's command target at that prefab, so the client streamed the prefab's empty input and the server applied it to the flagship. The client's prediction sailed on while the server ship lay at its spawn point in harbour peace.

## Steam lobby hosts

See the game guide "Make a four-player co-op game on Steam" for setup. The optional jage-steam package exposes `Jage.Steam.SteamParty`. Open the party once and pump it on the game thread, including while its menus are closed. Choose a visibility and slot count before hosting. The default is four friends-only slots including the owner.

Start requires every active member's ready flag. The owner creates a server through `Sessions.HostLocal`, attaches the relay listener, admits the local client over loopback and publishes the owner's id. Each member must select Ready locally, even on a launch into an active game. Friends-only owners also check Steam friendship before admission. Only public and friends-only rooms include a join link in rich presence.

Leave `SteamParty.DirectEndpoint` empty to keep traffic on the relay. To offer direct UDP, supply the host's numeric address and port before starting. The owner writes the bound endpoint to `jage.direct`. Each ready member tries that endpoint and falls back independently to Steam relay (chapter 25). The grant travels over Steam on both routes. Call `party.End()` as owner to clear the start marker and return everyone to the room. Losing transport returns a player to that room with Ready cleared. A lobby id or an invite lets someone find a room. Admission still requires a validated Steam ticket for the connecting identity. Removal revokes that identity. While the owner's machine loads and its game thread stands, the keep-alive thread moves the relay's datagrams through `NetRelay.Exchange`, and the members wait for him instead of losing the session: read `NetServerStanding` on the client's connection to show it (chapter 27). On an owner change the party stops the old worlds and the new owner can start another round. Dispose the party on game shutdown.

Set `JAGE_STEAM_PLUGIN` to the absolute path of the game's native jage_steam module built with `JAGE_STEAM_DEVELOPMENT=ON`. Run `jage steam lobby create` or replace `create` with `invite`, `join`, `transfer`, `kick`, `data`, `chat` or `presence`. The MCP twin is `cli.steam` with the same arguments. Each operation runs a fake scenario, prints a JSON result and exits with zero on success.
