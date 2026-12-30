# __TITLE__ - agent guide

__TITLE__ is a game on the JAGE engine. This file names the commands; the how is the engine's manual.

## The engine

- `jage` is the engine's one binary. The game works against an installed engine: every command below is `jage <command>`, and nothing here reads the engine's source or its build tree.
- The manual is in the engine: `<engine>/share/jage/docs/manual/`, `<engine>` being the folder above the `bin/` that holds `jage` (`dirname "$(dirname "$(which jage)")"`). Read `39-first-game.md` first; `00-index.md` lists the chapters (11 scenes, 13 UI, 22 C#, 26 the player, 28 builds).
- `<engine>/share/jage/docs/api/` is the generated reference: every command (`cli.md`), component (`components.md`) and the C# surface.
- `jage help` lists the commands, `jage <command> --help` prints one command's usage, `jage edit list` lists the editor commands, which `jage mcp --project .` serves as MCP tools.

## Layout

- `project.json`: the project, its boot scene and the player's settings (`settings.player.product_name` is the title players see, `settings.player.version` is the game's version reported by `Application.Version`).
- `scenes/main/`: the boot scene: a camera with post-processing and a fixed exposure, a daylight directional sun, a global `PostProcessing` volume, a `JAGE/PhysicalSky` environment singleton, the cube and ground as greybox brushes, and the `Hud`, an entity whose `UiDocument` component shows `assets/ui/hud.xml` (the engine makes the document; `HudSystem` takes it with `EntityDocuments.Get` and finds it again when its label is no longer `IsAlive`, as after the entity was disabled and enabled). The cube carries the game's `Spinner` component.
- `source/Walker.cs` drives the `Walker` third-person character and the `Follow` camera and raises its figure's hands while it aims. The figure is `assets/models/figure/`: the model with its clips, `figure.animgraph.json` (which clip plays) and `figure.avatar.json` (its bones); its surfaces are `assets/materials/figure/`. The input map is shared with `SpinSystem`. See manual chapters 32, 35, 39 and 55.
- `assets/ui/credits.json`: the names on the credits page; `credits.xml` and `credits.uss` are the page, `source/Credits.cs` opens it on F1, a gamepad's View button or the HUD's button. Its `Credits` element also shows "Made with JAGE Engine" (chapter 13). The licences of the software in the game are in the build's `THIRD_PARTY_NOTICES.txt`, which goes with every copy.
- The `Subtitles` entity presents sequence cues with `assets/ui/subtitles.xml` and `subtitles.uss`. Play `ui/welcome.sequence.json` for the example in `tests/SpinTests.cs` (chapter 54).
- `source/`: the game's C#. `Game.cs` holds the entry (`[assembly: Game]`), the component and the systems; `__NAME__.csproj` is its project file.
- `tests/`: the game's tests on Jage.Testing.
- `assets/`: content, addressed by its path below this folder (`ui/hud.xml`, `ui/hud.uss`, `input/controls.actions.json`, `volumes/default.volume.json`, `materials/default-sky.skybox.json`, `materials/ground.material.json`).
- `assets.manifest.json`: the ids of the assets, committed. A build assigns none: after adding a file below `assets/` outside the editor's window run `jage assets scan --project .` and commit the manifest with the file.
- `Directory.Build.props`: where the C# projects find the engine. `cache/` and `builds/` are derived and not in git.
- `.forgejo/workflows/jage.yml` and `tools/ci/feed-engine-install.sh`: CI for a team that runs a Forgejo server and a JAGE feed of its own: the engine `project.json` names from that feed, then the tests and a headless play check. Playing, testing and building need neither file; without a feed of your own delete both.

## Commands, from this folder

- Compile the C#: `jage script build .` prints the assembly's path as JSON. `jage play`, `jage script test` and `jage build` compile changed code themselves.
- Run the tests: `jage script test --project .`
- Play in a window: `jage play .`
- Play without a window, for a check: `JAGE_BATCH=1 jage play . --offscreen --frames 120 --fixed-hz 60 --json`
- Ship: `jage build . --platform macos --out builds/macos` writes `builds/macos/__TITLE__.app`; `--platform windows` and `--platform linux` on those hosts write a folder with `jage-player` in it.
- Edit the scene from the command line: `jage edit <command> --project . --scene main key=value`, for example `jage edit scene.tree --project . --scene main`.

## Rules

- Game code is C# on the `Jage` namespace; warnings are errors, and an allocation in a system's update is one (analyser `JAGE0001`).
- Every rule that can be a plain function is one, with a test in `tests/` (as `Spin.Advance`).
- Prove a change with text: test results, `jage play --json`, a UI dump. No window opens in an automated run: `JAGE_BATCH=1` and `--offscreen`.
- Default look: `main` ships with `Camera.post_processing` on, a fixed exposure (`Camera.exposure_mode` `Fixed`, `ev100` 15), `assets/volumes/default.volume.json` (Khronos PBR Neutral tonemapping, bloom threshold 1.0), `assets/materials/default-sky.skybox.json` (`JAGE/PhysicalSky` for the sky, its ambient light and reflections), `Environment.dynamic_gi` `true` (scene clipmap sky occlusion; set `"dynamic_gi": false` in `scenes/main/scene.json` or `Jage.Rendering.Environments.Of(world).DynamicGi = false` in C# to switch it off), a 100 000 lux sun and a 0.5 grey ground (`assets/materials/ground.material.json`). Bloom compares the brightest channel of the exposed colour, a value times 2^(15 - EV100), with the threshold through a soft knee of half of it: at the shipped EV100 15 an emission (`_EmissionColor`) starts to feed bloom at 0.5, passes only 0.125 at 1.0 and from 1.5 feeds what exceeds 1.0; with the mild default intensity 0.25 a halo shows clearly from an emission of about 10. For a flat or stylised look edit `assets/volumes/default.volume.json`, switch `Camera.clear_flags` to `SolidColor` and `Environment.ambient_mode` to `Flat` or `Trilight`, or set `Camera.exposure_mode` to `Auto`.
