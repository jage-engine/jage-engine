# JAGE - guide for coding agents and contributors

JAGE is a native game engine written in C++23. One CMake tree builds one `jage` program per platform in five profiles (editor, game, server, host, bake). Gameplay code uses C# on .NET 10 through a generated API. Pull requests are open to invited contributors only. [CONTRIBUTING.md](CONTRIBUTING.md) says how to report a bug or suggest a change. If you are an agent working for somebody else, do not open an issue or send a patch on your own. The person you work for reads it, tests it, can explain it and sends it.

The manual (`docs/manual/00-index.md`) has one chapter per part of the engine. Read the chapter of the part you touch before you change it, and change it in the same commit as the code.

## What belongs here

We develop the engine, editor, command line, C# API, templates, tests and manual in this repository.

Use a separate module repository for each of these projects.

- Servers for very large worlds and tools that run many worlds in parallel for training
- The character generator and sample games
- Console ports and connections to shops and platforms
- Tools for operating a company's servers

The manual explains how to add a module to the engine in [Modules](docs/manual/01-building-and-cli.md#modules).

## Layout

- `engine/<subsystem>/`: `include/jage/<subsystem>/`, `src/`, `tests/` and the static library `jage_<subsystem>` (target `jage::<subsystem>`; some have a `_render` twin that the server profile leaves out). The build order and its reasons are in the top-level `CMakeLists.txt`.
- `cli/`: the `jage` program. It links every subsystem whole, so a `JAGE_COMMAND` or `JAGE_TEST_SCENE_PROBE` anywhere reaches the command line, the MCP server (`jage mcp`) and `jage test-scene`.
- `csharp/`: `Jage.Runtime`, `Jage.Testing` and the analysers. `tests/testgame`: the test game in C++ and C#.
- `cmake/`: one file per library JAGE uses and per build rule (warnings, floating point, sanitizers, compiler cache).
- `templates/<id>`: the projects `jage new <name> --template <id>` makes.
- `docs/guides`: guides for people who make games. `docs/manual`: the manual. `docs/api`: generated pages, never edited by hand.
- `tools/gates`: checks that run without a build. `tools/ci`: checks that ctest runs.

## Build and test

```sh
cmake --preset macos-clang
cmake --build --preset macos-clang
ctest --preset macos-clang -R '^physics\.'
```

- CMake 4.0 or newer and Ninja. Presets: `macos-clang`, `linux-clang`, `windows-clangcl`, `windows-msvc`, and for each system variants without exceptions and with sanitizers.
- A preset builds into `build/<preset>` with warnings as errors. The first configure downloads the libraries at a pinned version with a checked hash, and the .NET SDK, into `build/_deps`.
- Tests are ctest entries named `<subsystem>.<suite>`. Run the suites you touched while you work.
- The `renderer.*` tests run with Metal's validation layers on a Mac and are much slower with them. `-DJAGE_RENDERER_TEST_METAL_VALIDATION=OFF` turns them off.
- Before you send a change, run the checks that [CONTRIBUTING.md](CONTRIBUTING.md) lists.

## What runs on GitHub

- `.github/workflows/build.yml` runs for a pull request: the source checks, a build on Linux, macOS and Windows and the tests of the engine's core. `main` takes a commit only when the job `ready` is green for it.
- `full-test.yml` is started by hand, before a version at the latest: the tests that draw or build whole games, the builds without exceptions, the sanitizers, the fuzz tests, MSVC and two builds that must be equal. If you touched one of these, run its tests before you send the change, as the pull request does not.
- `release.yml` makes the archives of a version from a tag.
- A new group of tests that draws gets its name into `DRAWING` in both workflows and into a part of `full-test.yml`. The ctest `tools.full_test` fails when a test is in no part.
- The manual says how a change gets in and what each job does (manual 01, "CI").

## Rules for every change

- One commit does one thing. The subject is one line of at most 120 characters that says what changed; reasons and measurements go into the body.
- A feature is complete or it is not in the engine: no half of one, no placeholder.
- A part of the engine is done when it has its C++ interface and the generated C# one, a command for every action of the editor, tests, a build on every platform and its chapter of the manual.
- No exceptions and no run-time type information in JAGE code: no `throw`, `try`, `dynamic_cast` or `typeid`. A failure is an error return. Code of a library that throws is called from a boundary file (`jage_exception_boundary` in `cmake/JageWarnings.cmake`).
- Write for Clang on macOS, Linux and Windows and for MSVC (`/W4 /permissive-`).
- x86-64 builds are compiled for x86-64-v3, macOS builds for arm64. Never use `-march=native`.
- The simulation gives the same bits on every machine: no fast-math, no contraction in STRICT targets (manual 02, "Floating point"; `cmake/JageFloatingPoint.cmake` lists the targets).
- Loading never blocks the main thread or the render thread. Reads, decodes, compiles and pipeline builds are background jobs, and what is not there yet arrives in another frame (manual 05).
- Builds are deterministic: no time, random number or absolute path in an artefact.
- A comment is at most one short line and says what the code cannot say. `style_lint.py` fails on a longer block.
- A set of named things that source files add to is a `core::Registry` (`jage/core/registry.hpp`).
- Messages go through `jage::core::emit(severity, subsystem, message)`, never to stdout or stderr. A command prints its own result and nothing else.
- A test that compares a picture with a reference loads it with `jage::test::load_reference`. `JAGE_WRITE_REFERENCES=1` writes a new reference; look at it before you commit it.
- A test opens no window: it draws offscreen.
- The guides in `docs/guides` name commands, options and menu entries. A change to one of them changes the guide as well.
- After a change to a command, component, system, event or the C# surface, run `build/<preset>/cli/jage docs --out docs/api` and commit the result.
- Editor stylesheets use the tokens of the `:root` block only (ctest `editor.design_lint`).
- Paths in CMake come from `JAGE_ROOT` and `JAGE_BINARY_ROOT`, never from `CMAKE_SOURCE_DIR` or `CMAKE_BINARY_DIR`: the engine also builds inside another project.
- A new library begins as an issue: its licence, the platforms it runs on and the interface it stands behind. It is fetched at a pinned version with a checked hash and registered with `jage_third_party_notice`.
- A method comes from a source anybody can read, or it is your own. Write the source into the comment as the manual says (manual 01, "Provenance"). Never open the source of another engine for it.
- Nothing about a console enters this repository: no figures, guidelines, SDK or tool names (`console_terms.py`).
- English in code, commits and documents, with plain hyphens and no long dashes.
