# 53 - Server authority and cheat protection

## Game guide - Check what a player can do

Let the server apply each request to the player it authenticated. Give movement and actions limits that fit the game. Collect violations during play before you decide which ones should remove a player.

### Try a movement policy

1. Save the example as `authority.json`. Speeds use metres per second. A step is one server tick.
2. Start your game's server with the policy.
3. Connect two players. Check that the ordinary player's movement still works when the other player makes a jump.

```json
{
  "classes": {"default": {"max_speed": 10, "max_step": 8, "window_ticks": 1}},
  "checks": {
    "movement.speed": {"respond": "correct", "weight": 2},
    "teleport": {"respond": "correct", "weight": 5},
    "rate.CannonFire": {"per_second": 4, "burst": 6, "respond": "drop"}
  }
}
```

```sh
jage serve . -- --server harbour --port 7800 --authority authority.json
```

`--authority` is an option of the hosted server (chapter 33), which a game reads through `ServerSettings.FromArguments`. The example limits an event named `CannonFire`. Replace that name with the event from your game. Before moving a player to a new spawn point, let the server allow the jump with `Authority.Allow(world, player, CheckKind.Teleport, 2)`.

### Inspect a decision

Read the violations of a step in a server system and log what a rule saw. `Authority.Violations(world)` answers them as JSON, `Authority.Score(world, connection)` the connection's score.

```csharp
string seen = Authority.Violations(world);
if (seen != "[]") Log.Info("cheats", seen);
```

| Response | What happens |
|---|---|
| log | Record what the check saw |
| correct | Put the body back at its last accepted pose. A `CharacterMotor` on it loses its speeds and its place on the ground, so nothing carries it on from where it was |
| drop | Suppress the action before game code receives it |
| kick | Send the player a notice and close the connection |
| ban_temporary | Send the player a notice with the end of the ban and close the connection; who admits logins refuses the account until then |

Only a human operator can issue a permanent ban. A player report carries no score. Review the measured value, limit, check, account and server tick before acting.

### Measure the tick

```sh
jage net session bench --clients 1000 --seconds 5 --repeats 3 --authority cheat --json
```

Compare `off`, `on` and `cheat` with the same settings. In the last run one in fifty agents jumps every tick. The report separates movement time from the whole server tick. A higher server time alone does not identify a player who broke a rule.

The `replication.bench` suite also reports schema checks, rate and cooldown, reach with a static ray, scoring with record creation and a changed ledger of 1000 balances. Run it with verbose test output to see the mean, median, 99th percentile and maximum in milliseconds.

## Engine reference

`ServerReplication::authority()` owns checks for one world. The C++ interfaces are in `jage/replication/authority.hpp` and `jage/replication/anticheat.hpp`. The server profile runs them with the same floating-point rules as simulation. The client can predict movement and request an action. Only the server can declare a check, change policy, adjust a balance or approve an agent.

### Configure a server

Set the `authority` object in `project.json`, supply its complete JSON in `ServerSettings.Authority`, or pass a file with `--authority`. The last one named wins. `Authority.SetPolicy(world, json)` replaces the policy of a running server, and whoever hosts the server can keep that replacement and set it again after a restart. The policy is replaced as a unit. A malformed number, unavailable required provider or unknown check rejects the replacement and leaves the active rules intact.

If a game update invalidates the policy, startup names the invalid rule and the server does not start: pass a valid policy with `--authority <file>`. A schema reload rebinds target and press fields by name. When binding fails, the server refuses affected actions, reports an engine error and sets `bindings_valid` to false until a valid policy or schema is loaded.

```json
{
  "leak_per_second": 0.5,
  "thresholds": {"kick": 40, "ban_temporary": 120},
  "ban_temporary_seconds": 86400,
  "keep_days": 30,
  "classes": {
    "default": {"max_speed": 9.5, "max_vertical_speed": 30, "max_acceleration": 40,
                "max_step": 8, "tolerance": 1.15, "window_ticks": 15}
  },
  "checks": {
    "movement.speed": {"respond": "correct", "weight": 2},
    "movement.vertical": {"respond": "correct"},
    "movement.acceleration": {"respond": "correct"},
    "teleport": {"respond": "correct", "weight": 10},
    "rate.CannonFire": {"respond": "drop", "per_second": 4, "burst": 6},
    "cooldown.Trade": {"respond": "drop", "ticks": 15},
    "protocol.route": {"respond": "drop", "weight": 5}
  },
  "providers": {"require": [], "timeout_seconds": 60, "on_failure": "kick", "forward": "correct"}
}
```

An unnamed check has weight zero. For unnamed protocol checks the server kicks after more than `max_invalid_per_second` refusals in one second. A command message counts `protocol.tick` once, however many of its groups and ticks miss the window. `protocol.tick` is also the exception to the kick: a command tick outside the window comes from a client clock that runs ahead or behind after a stall, a resume or a jittery link, and such an honest client sends a refused group every tick until its clock resyncs, 60 a second at 60 Hz. Those groups are refused and recorded but never kick. A game that wants to punish a client that holds its clock outside the window names `protocol.tick` with a weight or a response. A hostile client gains nothing from it. The transport's receive limit (`command_rate`, 480 messages a second with a second's burst) drops what is over it. The command bucket (`command_burst` 64, refilled by two a tick) decodes at most that, so after its burst at most two records a tick. A route or a server that stalled delivers up to ten seconds of commands at once, so the first ten seconds' worth over the bucket (300 messages at 30 Hz, refilled by one a tick) is dropped without a record. Every further one is a `protocol.flood`, which does count, so a flood is kicked within ticks, nothing it sends during the 2.5 s notice is decoded, and then the connection closes. On a Mac mini a client that sent 600 messages a frame left 63 tick records and 48 flood records in its first tick and none after (`replication.authority_policy` `a_flood_of_ticks_past_the_window_is_bounded_and_closed`).

Each connection carries `NetAuthority`. On a violation the server subtracts elapsed ticks times the leak, floors at zero, then adds the weight times 256. Scores use 1/256 points. Each tick of decay uses 16 more fractional bits, with a minimum of one fractional unit for a positive rate. Fractions carry across reports.

The stronger response wins. A zero threshold disables it. A nonzero permanent threshold and a permanent check response are errors. A temporary ban needs a duration of 1 to 604800 seconds. A guest without an account gets a kick.

A save record has room for the score and its capture tick (`authority`), so a server that stores its characters can carry it over a login: it decays the score by whole seconds since the record's saved UTC time, then uses its own ticks. Taking back a lingering body also accounts for the time away.

### From input to record

1. The receive path checks the route, ownership, schema ranges, finite values, tick window and flood limits. These refusals remain in force regardless of the policy. They emit `protocol.route`, `protocol.ownership`, `protocol.range`, `protocol.tick` and `protocol.flood`. The event flood limit is `max_events_per_tick` events of one connection in a tick, and after a silence of a quarter second or more, without any packet and so without a keepalive, or a standstill of the server as long, one more for each of its ticks, so the backlog of a stall is no flood; without a silence the first event past the limit closes the connection. Commands still in flight for a held crossing body have no effect. After death, disable, despawn or reassignment, the old owner cannot steer the body. The server discards commands for a body the connection once controlled without a record: its client sends the neutral input while the body is disabled (chapter 27), and hears a round trip later that a living body got another owner. That ends once the connection acknowledges a snapshot newer than the despawn. A connection out of game gets no snapshot once its ghosts left it, so it is never blamed for a body that went meanwhile. A client that never controlled the body has no grace. A request aimed at nothing, or at a ghost the client still shows, is refused without a record too: the target may have been disabled or have left its interest on the way.
2. A rate bucket spends one token per accepted event or press. Use `rate.SeaHelm.fire` for the fire field of the example input. Cooldown counts simulation ticks since the last accepted action. Presses use the applied input tick. Events have no sender tick. For event cooldowns longer than one tick, the server allows one tick of arrival jitter and charges an early acceptance to its scheduled tick. A stream cannot gain a tick on every action. Rejected actions do not spend a token. The check runs before publication to game handlers, including the release of held events.
3. For an interaction with another body, configure a named target. For example, `"reach.LootRequest":{"target":"corpse","reach":3,"line_of_sight":true,"respond":"drop"}` in `checks` permits that one reference to point at a live, enabled ghost in the sender's interest. Other references still require ownership. A position field also works. The server reads lag history at the view tick derived from the sender's interpolation delay. A static collider can block the ray. If either body has no pose in that frame the request is dropped without scoring the sender.
4. `net.authority.track` checks commanded transforms in LateSimulation, before snapshots. `AuthorityClass.class_hash` selects a class by the engine's name hash. The default class applies without a match. Displacement uses local coordinates, a double precision anchor and squared limits. A parent or commander change, an allowed jump or a gap between measurements renews the anchor. The first complete window establishes velocity. Acceleration starts with the second window. Horizontal speed includes the server's speed bonus. Speed, vertical speed and acceleration corrections restore the position and rotation at the start of the window. A teleport correction restores the preceding pose. Both clear motor velocity and reconcile through replication. The hosted server allows the jumps it makes itself: a body taken back and a respawn.
5. Declare a signed integer balance of up to 64 bits or an unsigned one of up to 32 bits with `.ledger("gold")` or `[Ledger("gold")]`. Use a ledger name of at most 185 bytes. Transfers must conserve the sum. Call `Authority.Mint(world, "gold", amount)` when creating value and `Authority.Burn` when consuming it, including intentional spawns and destruction. The hosted server books a body that leaves; who restores a body from a record books it as an arrival (`Authority::book(entity, true)`, C# `Authority.Mint`). The audit caches each chunk's contribution by serial, change version, enabled version and count. It discards vanished chunks. A discrepancy emits an error and a `ledger.gold` record.

### Game rules

Declare the check before using its name in a policy. In this example the game defines an event with a corpse reference and opts that field into the reach rule above.

```csharp
Authority.Declare(world, "loot.distance", CheckKind.Game);
Authority.Check<LootRequest>(world, "loot.distance", static (in CheckContext c, in LootRequest item) =>
{
    double distance = c.Distance(c.Sender, item.corpse);
    return distance <= 3 ? CheckResult.Pass : c.Fail(distance, 3);
});
```

The callback can also use `Connection`, `Tick`, `ViewTick`, `PositionAt` and `LineOfSight`. A failed game rule drops the event and records a violation. If the callback throws, the engine drops just that event, records no violation, increments `check_faults` in authority status and emits one diagnostic per check registration. The next event runs the check again.

Use `Authority.Report` for a rule in a server system, `Score` for a connection's current score, `Violations` for this tick and `ReportPlayer` for a zero-weight report. The generated API group `JAGE_ABI_AUTHORITY` also serves native game modules. Game unload removes managed checks and providers.

### Review and sanctions

What the engine keeps is this step's list: `Authority.Violations(world)` in C#, `ServerReplication::authority().this_tick()` in C++. Each entry has the check, the connection, the account and the character, the measured value and its limit, the response and the server tick. A game that wants a history writes those entries into its own store or sends them to its own service, with a bound of its own per account and per step, so that one flooding player cannot push another player's entries out.

`kick` and `ban_temporary` close the connection after the notice. The client receives `AuthorityNotice` before the close, with codes 1 for kick, 2 for temporary ban, 3 for permanent ban, 4 for required protection and 5 for verification failure. Replication has no wall clock, so the host sets the UTC end a temporary ban's notice names (`Protection::set_ban_until`), and without it that value is zero. The engine keeps no list of banned accounts: the game that admits the logins refuses the account until its ban ends (`Sessions.Disconnect(server, connection, gameCode)`, chapter 29), or an engine module that stores accounts does. A guest without an account gets a kick.

### Protection providers and identities

Register an `AntiCheatProvider` with `register_provider`, or an `IAntiCheatProvider` with `AntiCheat.Register`. A module supplies the implementation. Each required provider must report Protected before admission, except for a verified platform or operator exemption. A client whose main thread stands still keeps its connection (chapter 25, "A peer that stands still") but answers no provider meanwhile: one that has not reported Protected `timeout_seconds` after it joined is refused all the same. The host offers local state, peer state, peer action and send callbacks. The server receives the session name at startup. For multiple local clients, use the host passed to `receive_from` or `ReceiveFrom` to reply on the correct connection. Host callbacks expire on a failed start or at shutdown.

The two reliable events `AntiCheatClientMessage` and `AntiCheatServerMessage` carry up to 1024 opaque bytes each.

The event budget applies separately to each peer. `send` and `Send` return false when the payload, connection, budget or transport prevents queueing. Keep the payload and retry on the next provider tick when the peer is still connected.

A peer action produces `provider.<name>.<reason>`. Set `provider.<name>` for all reasons and use the exact reason to override it. Use `log` to investigate. The native `BanPermanent` request defaults to a kick. C# offers Kick and BanTemporary. Only an operator can impose a permanent ban. Providers receive reports and records at or above the forward threshold, plus temporary sanctions. Read `AntiCheat.Local` and `AntiCheat.Providers(world)` for the UI.

The null provider gives no protection. An unkeyed test build of the CLI can register `test` with `JAGE_ANTICHEAT_TEST=1`. Its default is protected. Set `JAGE_ANTICHEAT_STATE` to `unprotected`, `violated` or `silent` to exercise refusal and timeout. The installed binary excludes it.

A connect token can seal the identities a login service verified (`net::TokenClaims::identities`, chapter 29, "Tickets"). Byte 20 of user data is the count, followed by up to three little-endian provider hashes, each with a byte length and up to 68 subject bytes. The original account, character and flags remain at the same offsets. Bits 1 and 2 mark verified platform and operator exemptions.

The issuer of the token decides who is exempt, so a login service grants that flag to no player on its own word. The provider reads its own subject through `PeerIdentity`.
