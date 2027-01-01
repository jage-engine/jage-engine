<p align="center">
<img src=".github/images/jage.jpg" alt="The JAGE logo in front of six scenes from the engine: a coral reef, a snowboarder, a mountain, a sailing ship, a pixel-art farm and a space battle.">
</p>

<h1 align="center">JAGE - Just Another Game Engine</h1>

<p align="center"><b>The native game engine for 2D, 3D and multiplayer.</b><br>
<a href="https://jage.io">Website</a> · <a href="docs/guides/01-quickstart.md">Your first game</a> · <a href="docs/guides">Guides</a> · <a href="docs/manual/00-index.md">Manual</a> · <a href="docs/api">API reference</a></p>

We build our own games on JAGE, among them two MMOs that are in playtest. We share the engine we work with ourselves to support other developers.

JAGE is written in C++23 and draws with Metal, Direct3D 12 and Vulkan. You build your scenes in a full editor on macOS, Windows or Linux and write your gameplay in C# on .NET 10. `jage build` turns the project into a standalone game: the engine runtime, your C# code compiled to native code, and your packed assets. Players do not need to install .NET.

<p align="center">
<img src=".github/images/editor.jpg" alt="The JAGE editor with the hierarchy, the scene of a village by a pond, the inspector and the project's models.">
</p>

## What you can build

Our own games and scenes. JAGE draws every one of them, and [the gallery](https://jage.io/gallery) shows them in motion.

<table>
<tr>
<td width="50%"><img src=".github/images/open-world.jpg" alt="A flowering mountain slope with spruces and rocks below snow-covered peaks and clouds."><br><b>Open world.</b> Terrain, forests, ground cover and volumetric clouds, drawn as a 4K still.</td>
<td width="50%"><img src=".github/images/sailing.jpg" alt="Sailing ships with full sails on a blue sea."><br><b>Online game at sea.</b> Open sea, wakes and long shadows.</td>
</tr>
<tr>
<td width="50%"><img src=".github/images/space.jpg" alt="Fighters race past huge ships above a planet, with lasers and an explosion."><br><b>Space battle.</b> Lasers, engine trails, fire and glow.</td>
<td width="50%"><img src=".github/images/reef.jpg" alt="A shoal of blue fish above a coral reef with light on the sand."><br><b>Under water.</b> Caustics, light shafts and shoals.</td>
</tr>
<tr>
<td width="50%"><img src=".github/images/blocks.jpg" alt="A mage fights a crowned stone giant in a world made of blocks."><br><b>Block world.</b> A role-playing game with spells and dynamic light.</td>
<td width="50%"><img src=".github/images/pixels.jpg" alt="A pixel-art island with a farmhouse, a windmill, animals and a river."><br><b>2D.</b> Pixel art, sprites and sorting layers.</td>
</tr>
<tr>
<td width="50%"><img src=".github/images/snow.jpg" alt="A snowboarder leaves a track in the snow of a sunny mountain."><br><b>Snow.</b> The board leaves a track that stays.</td>
<td width="50%"><img src=".github/images/race.jpg" alt="Hovering racers on a track between skyscrapers at sunset."><br><b>Racing.</b> High speed through a city.</td>
</tr>
</table>

## Features

- **Rendering.** Metal on macOS, Direct3D 12 on Windows and Vulkan 1.3 on Linux, behind one render graph. Physically based materials, global illumination, volumetric clouds and fog, temporal anti-aliasing, post-processing and a shader graph. Shaders are written in Slang.
- **Scripting.** C# gameplay on an entity component system, hot-reloaded in the editor. Release builds compile it with NativeAOT. Modules can also be written in C++.
- **Worlds.** Terrain, oceans, lakes and rivers, weather and time of day, roads, trees and ground cover, with streaming for large maps.
- **Physics, navigation and animation.** Rigid bodies, joints and character controllers on Jolt Physics, navigation meshes, animation graphs, inverse kinematics and cutscenes.
- **Audio and effects.** Mixer buses, spatial sound and music, and particle systems on the CPU or the GPU with a node editor.
- **2D.** Sprites, sprite atlases, sorting layers and 2D physics.
- **Multiplayer.** A player hosts, or you run a dedicated server. Replication with client-side prediction over an encrypted UDP transport.
- **Automation.** Editor commands also run headless from the command line and over MCP, for build machines and coding agents.

The project templates are a third-person 3D game, a 2D platformer, a co-op game for up to four players and an empty project.

## Platforms

| | macOS (Apple silicon) | Windows (x86-64) | Linux (x86-64) |
|---|---|---|---|
| Editor and command line | yes | yes | yes |
| Build games for this platform | yes | yes | yes |

Games written in C++ can also run in the browser through WebAssembly. You build the web player from source. C# games do not run on the web.

JAGE is at version 0.x: APIs and file formats still change between versions. The manual describes how to migrate a project.

## Download

Prebuilt versions for macOS, Windows and Linux are on [jage.io](https://jage.io) and on the releases page of this repository. You only need to build from source if you want to change the engine.

GitHub Actions builds every release from its tag. The releases page lists the SHA-256 checksums and carries a build attestation. [How a release is made](docs/manual/01-building-and-cli.md#how-a-release-is-made) describes each step.

## Build from source

You need CMake 4, Ninja, Python 3 and a C++ compiler: Xcode 26.6 or newer on macOS, Visual Studio with clang-cl on Windows, Clang on Linux. The first configure downloads the pinned third-party libraries and the .NET SDK, so it needs a network connection.

Clone the repository with its full history. The version comes from the Git tags, so a source zip or a shallow clone needs `-DJAGE_VERSION=<version>` at configure time.

On macOS:

```sh
cmake --preset macos-clang
cmake --build --preset macos-clang
./build/macos-clang/cli/jage editor
```

On Linux, use the preset `linux-clang`. On Windows, open the x64 developer prompt of Visual Studio and use `windows-clangcl`.

Create your first project:

```sh
./build/macos-clang/cli/jage new MyGame --template game
./build/macos-clang/cli/jage editor MyGame
```

`ctest --preset macos-clang` runs the tests.

## Documentation

- [Your first 3D game](docs/guides/01-quickstart.md) takes you from an empty folder to a finished build.
- [Make a game with a coding agent](docs/guides/12-coding-agents.md) shows how to work with Claude Code, Codex or a similar tool.
- [The guides](docs/guides) cover one task each: Blender models, C# scripts, UI, lighting, audio, effects, cutscenes, forests and roads.
- [The manual](docs/manual/00-index.md) has one chapter per subsystem. The first half of a chapter is for game developers, the second half for engine developers.
- [The API reference](docs/api) lists every command, component and C# class.

## Support and contributing

- Found a bug or missing a feature? Open an issue. The form asks for what we need to reproduce it.
- Want to change the engine? Pull requests are open to invited contributors only. [CONTRIBUTING.md](CONTRIBUTING.md) says how to suggest a change and how to become a contributor.
- Found a security vulnerability? Please do not open an issue. [SECURITY.md](SECURITY.md) says where to report it.
- Anything else: support@jage.io

## Who makes JAGE

JAGE is made by Daniel Schemann from SilentFuture, a game studio in Germany.

The Pro Add-ons, which are in development, add optional tools for making content. The engine is the same with and without them. The servers that run one online world across several machines are a separate module and not part of this repository.

## License

**JAGE is free and open source**: the whole engine is under the [Apache License, version 2.0](LICENSE). You pay nothing and we take no share of your sales. Everybody may use it, a single person as well as a large studio, for free and commercial games. You may change it and pass it on. A game made with it includes the text of [NOTICE](NOTICE) and the notices of the third-party libraries. `jage build` adds them for you.

Apache-2.0 excludes the JAGE and SilentFuture names and the JAGE logo files, including the icons in `engine/platform/icon` and the [logo kit](templates/logo-kit/README.md). You may say that your game is made with JAGE. Please do not name a changed engine JAGE. The pictures in `.github/images` show our games and are not under Apache-2.0 either. You may show them when you write about JAGE.

Files from others keep their own terms. See the [credits](docs/licensing/credits.md), the [file inventory](docs/licensing/assets.tsv) and the [downloads made by the build](docs/licensing/downloads.md).
