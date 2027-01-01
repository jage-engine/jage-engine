# __TITLE__ - agent guide

__TITLE__ is an online co-op game for up to four players on the JAGE engine. This file names the commands; the how is the engine's manual.

## The engine

- `jage` is the engine's one binary. The game works against an installed engine: every command below is `jage <command>`, and nothing here reads the engine's source or its build tree.
- The manual is in the engine: `<engine>/share/jage/docs/manual/`, `<engine>` being the folder above the `bin/` that holds `jage` (`dirname "$(dirname "$(which jage)")"`). Read `39-first-game.md` ("Template coop") first; `00-index.md` lists the chapters (25 network links, 27 replication, 29 hosting, 30 voice chat, 35 characters and physics, 51 the framework's menus and lobby screens).
- `<engine>/share/jage/docs/api/` is the generated reference: every command (`cli.md`), component (`components.md`) and the C# surface.
- `jage help` lists the commands, `jage <command> --help` prints one command's usage, `jage edit list` lists the editor commands, which `jage mcp --project .` serves as MCP tools.

## Layout

- `project.json`: the project, its boot scene, `settings.framework` (the menus, settings and lobby screens of the framework) and the player's settings, with the reasons macOS shows for the microphone and the local network.
- `scenes/main/`: the level every world loads: camera, sun, post-processing, the ground, the yard (a greybox of platform, ramp, block, stairs and wall), four `Coop.SpawnPoint` markers (seats 1 to 4) and nine `Coop.PropSpot` markers (kind 0 a crate, 1 a ball). The host world draws the players and props on them behind the menus.
- `source/Game.cs`: the entry, the components and events. `Coop.cs`: the rules (`Coop.FreeSeat`, `HoldPoint`, `ThrowVelocity`, `Carry`, `CleanName`) and the installer every networked world runs (ghost prefabs, the level, the server's and the client's systems). `Server.cs`: seats, names, ready marks, the round and its owner's orders, picking up, carrying and throwing, and freeing the prop of a player who left. `Client.cs`: the controls (the character command, the crouch, the hands), the character package's camera rig, the drawn ghosts (each player the figure of `assets/models/figure`), a `VoiceSpeaker` at each other player's head, the HUD. `Walker.cs`: a carrier's hands at its prop. `Party.cs`: the lobby behind the framework's screens, `LanParty` without Steam and `SteamCoop` with the jage-steam package; `PlayerName`, the name the player typed (the text setting `player.name`, never the computer's account name). `Menus.cs`: main and pause menu, the question for the name, the backdrop. `__NAME__.csproj` defines `JAGE_STEAM` when the project references the jage-steam package.
- `tests/`: the game's tests on Jage.Testing: the rules, the question for the player's name, a walk up the ramp and the stairs, and four players over the loopback and over UDP (join, ready, start, walk, right on the stick, crouch, a pause menu that lets go of the keys, pick up, a sprint with a prop, throw, radio, a carrier who leaves, a late player, back to the lobby).
- `assets/`: `input/controls.actions.json` (keyboard, mouse and gamepad), `ui/menus/` (main, name, pause, `menus.json`, `coop.uss`), `ui/hud.xml` and `hud.uss`, `ui/credits.json` (the names on the credits page, which the main menu opens; the page also shows "Made with JAGE Engine"; the licences are in the build's `THIRD_PARTY_NOTICES.txt`), `settings/settings.json` (the voice rows in the audio options), `audio/main.mixer.json`, `models/figure/` (the players' figure with its clips, its animation graph and its avatar), the materials (the figure's in `materials/figure/`, its shirt per seat, crate, ball, ground and yard), the sky and the volume.
- `localization/menus/`: English and German menu, HUD and lobby texts.
- `assets.manifest.json`: the ids of the assets, committed. After adding a file below `assets/` outside the editor's window run `jage assets scan --project .` and commit the manifest with the file.
- `Directory.Build.props`: where the C# projects find the engine. `cache/` and `builds/` are derived and not in git.
- `.forgejo/workflows/jage.yml` and `tools/ci/feed-engine-install.sh`: CI for a team that runs a Forgejo server and a JAGE feed of its own: the engine `project.json` names from that feed, then the tests and a headless play check. Playing, testing and building need neither file; without a feed of your own delete both.

## Commands, from this folder

- Compile the C#: `jage script build .`. Run the tests: `jage script test --project .`
- Play in a window: `jage play .`, then Play together and Host a game; the lobby shows a join code of six digits. Another instance, on this computer or on another one in the same network, chooses Find games, types the code and joins, or types the address the host sees when the list stays empty. The first Host or Join asks for a name; `--name` gives one without the question. A finished build does the same (JAGE manual, chapter 29, "Play in the local network").
- Two instances from the command line: `jage play . -- --host --join-code 424242 --name Ada` and `jage play . -- --join 127.0.0.1 --join-code 424242 --name Bea`; on another computer of the network use the host's address. `--port <n>` hosts on another port, `--discovery-port <n>` answers and asks searches on another one than 47800. With the Steam package in the project `--host` and `--join` are ignored unless `--lan` is given too.
- Steam: add the jage-steam package (`jage package add <folder of the package>`); the party then opens at the start and uses Steam lobbies, invites and the relay while Steam runs (app 480 in development, `Coop.SteamApp`), so an invitation accepted in the main menu joins; the owner's Back to the lobby keeps the group.
- Play without a window, for a check: `JAGE_BATCH=1 jage play . --offscreen --frames 180 --fixed-hz 60 --input tests/play.input.json --json`
- Ship: `jage build . --platform macos --out builds/macos`; `jage build . --platform linux` writes a player that also hosts.

## Rules

- Game code is C# on the `Jage` namespace; warnings are errors, and an allocation in a system's update is one (analyser `JAGE0001`).
- The server decides: seats, the round, where a prop is and who holds it. A client sends its character command and `Coop.Hands` as inputs and its name, ready mark and the owner's start or back to the lobby (`Coop.Order`) as events; the server cleans every name.
- Every rule that can be a plain function is one, with a test in `tests/`.
- Prove a change with text: test results, `jage play --json`, a UI dump. No window opens in an automated run: `JAGE_BATCH=1` and `--offscreen`.
