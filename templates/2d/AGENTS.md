# __TITLE__ - agent guide

__TITLE__ is a 2D platformer on the JAGE engine. The engine is installed separately; this repository holds the game's scenes, tileset, sprites, audio, code and tests.

## The engine

- `jage` is the engine's one binary. The game works against an installed engine: every command below is `jage <command>`, and nothing here reads the engine's source or its build tree.
- The manual is in the engine: `<engine>/share/jage/docs/manual/`, `<engine>` being the folder above the `bin/` that holds `jage` (`dirname "$(dirname "$(which jage)")"`). Read `39-first-game.md`, `46-sprites.md` and `guides/15-make-a-2d-game.md` first; `00-index.md` lists the chapters (11 scenes, 13 UI, 22 C#, 26 the player, 28 builds, 30 audio, 35 physics).
- `<engine>/share/jage/docs/api/` is the generated reference: every command (`cli.md`), component (`components.md`) and the C# surface.
- `jage help` lists the commands, `jage <command> --help` prints one command's usage, `jage edit list` lists the editor commands, which `jage mcp --project .` serves as MCP tools.

## Layout

- `project.json`: the project, its boot scene, `"view": "2d"` and the player's settings (`settings.player.product_name` and `settings.player.version`).
- `scenes/main/`: the boot scene:
  - `Camera`: an orthographic `Camera` paired with `Camera2D` (320 x 180 reference at 32 pixels per unit, integer scaling, pixel snap, following `Hero`) and `AudioListener`.
  - `Tiles`, `Decor` and `Background`: `TileLayer2D` entities using `assets/tilesets/level.tileset.json` with solid turf, subsoil, brick walls, seamless three-piece mossy ledges, 45-degree ramps, pillars with capitals, hanging lantern and recessed stone backwall.
  - `LanternLight`, `AmbientLight` (`Light2D`) and `ShadowEdge` (`Occluder2D`): warm point light at the hanging lantern casting a soft 2D shadow below the floating ledge, paired with a directional ambient fill so shadowed bricks stay readable.
  - `Hero`: `CharacterMotor` constrained to XY by `Body2D`, `TileFocus2D`, `AudioSource` (`assets/audio/pickup.wav`), `Hero` component and child `HeroSprite` (`SpriteRenderer` + `HeroVisual`).
  - `Pickup1` to `Pickup5`: five golden gems (`Pickup` + `SpriteRenderer`).
  - `Hud`: `UiDocument` showing `assets/ui/hud.xml` and `assets/ui/hud.uss` (counter and win banner).
- `source/Game.cs`: the entry (`[assembly: Game]`), components (`Hero`, `HeroVisual`, `Pickup`), pure rules (`PlatformerRules`) and systems (`MoveSystem`, `PickupSystem`, `HudSystem`).
- `assets/ui/credits.json`: the names on the credits page; `credits.xml` and `credits.uss` are the page, `source/Credits.cs` opens it on F1, a gamepad's View button or the HUD's button. Its `Credits` element also shows "Made with JAGE Engine" (chapter 13). The licences of the software in the game are in the build's `THIRD_PARTY_NOTICES.txt`, which goes with every copy.
- `tests/`: `PlatformerTests.cs` on Jage.Testing, plus `play.input.json` and `play.expect.txt` for the automated play check that wins the level.
- `assets/`: sprites (`sprites/hero.png`, `sprites/pickup.png`, `sprites/platform.png`, `sprites/tiles.png`), tileset (`tilesets/level.tileset.json`), pickup sound (`audio/pickup.wav`), sprite material (`materials/sprite.material.json`, `JAGE/Sprite-Unlit`), input actions (`input/controls.actions.json`) and HUD (`ui/hud.xml`, `ui/hud.uss`).
- `assets.manifest.json`: the asset ids and sprite import settings, committed. After adding a file below `assets/` outside the editor run `jage assets scan --project .` and commit the manifest with the file.
- CI: this folder holds none. For a repository on GitHub copy `.github` and `tools` from `<engine>/share/jage/templates/project-repo` into it: every push then runs the tests and a headless play check on the released engine `project.json` names (chapter 39, "Check your game on GitHub").

## Commands, from this folder

- Compile the C#: `jage script build .` prints the assembly's path as JSON. `jage play`, `jage script test` and `jage build` compile changed code themselves.
- Run the tests: `jage script test --project .`
- Play in a window: `jage play .`
- Play without a window, for a check: `JAGE_BATCH=1 jage play . --offscreen --frames 180 --fixed-hz 60 --input tests/play.input.json --fail-on warning --json`
- Ship: `jage build . --platform macos --out builds/macos` writes `builds/macos/__TITLE__.app`; `--platform windows` and `--platform linux` on those hosts write a folder with the program `__TITLE__.exe` or `__TITLE__` in it.
- Edit the scene from the command line: `jage edit <command> --project . --scene main key=value`, for example `jage edit scene.tree --project . --scene main` or `jage edit tile.paint --project . --scene main layer=Tiles tile=1 x=2 y=3`.

## Rules

- Game code is C# on the `Jage` namespace; warnings are errors, and an allocation in a system's update is one (analyser `JAGE0001`).
- Every rule that can be a plain function is one, with a test in `tests/` (as `PlatformerRules`).
- Prove a change with text: test results, `jage play --json`, a UI dump. No window opens in an automated run: `JAGE_BATCH=1` and `--offscreen`.
