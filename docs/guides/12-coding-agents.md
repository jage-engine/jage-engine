---
title: Make a game with a coding agent
summary: Connect Claude Code, Codex or another MCP client to your project, then look, change, write C#, play and build by asking.
category: getting-started
level: beginner
minutes: 15
---

# Make a game with a coding agent

A coding agent such as Claude Code or Codex can work in your JAGE project. It looks at the scene, changes it, writes C#, plays the game, takes a picture, runs your tests and builds the app. In this guide you connect one and make a ball bounce.

The agent talks to the engine through the Model Context Protocol (MCP), the way agents use other programs. On the engine's side that is one command, `jage mcp`.

## Step 1: Get a project and the command

You need three things.

1. A project from the **3D game** template, called `Glimmer` here: [create the project](01-quickstart.md#step-3-create-the-project).
2. The command `jage` on your `PATH`: [put jage on your PATH](01-quickstart.md#put-jage-on-your-path). Check it with `jage version` in a new terminal.
3. Your coding agent, installed and signed in. It is a product of its own, with its own terms and prices.

Open a terminal in your project folder. On a Mac, in Terminal:

```sh
cd ~/"JAGE Projects/Glimmer"
```

On Windows, in PowerShell:

```powershell
cd "$HOME\JAGE Projects\Glimmer"
```

## Step 2: Connect your agent

Follow the part for your agent. Where you see `/Users/you/JAGE Projects/Glimmer`, write the full path of your own project folder.

### Claude Code

Run these two lines in your project folder.

```sh
claude mcp add --transport stdio jage -- jage mcp --project "$PWD"
claude
```

The first line adds a server called `jage` for this project only, on your machine. The second starts Claude Code. Type `/mcp` there: `jage` shows as connected.

### Codex

Add these lines to the file `config.toml` in the folder `.codex` of your home folder.

```toml
[mcp_servers.jage]
command = "jage"
args = ["mcp", "--project", "/Users/you/JAGE Projects/Glimmer"]
tool_timeout_sec = 600
```

The last line gives a long task such as a build ten minutes; without it Codex stops a tool after 60 seconds. On Windows, put the path in single quotes, `'D:\JAGE Projects\Glimmer'`. Then run `codex` in your project folder and type `/mcp` to see the server.

### Another MCP client

Set up a local server of the type `stdio`. Its command is `jage`, and its arguments are `mcp`, `--project` and your project folder. Many clients take it in this form.

```json
{
  "mcpServers": {
    "jage": {
      "command": "jage",
      "args": ["mcp", "--project", "/Users/you/JAGE Projects/Glimmer"]
    }
  }
}
```

If your client does not find `jage`, write the full path of the program as the command. On macOS it is `/Applications/JAGE.app/Contents/Resources/engine/bin/jage`. On Windows it is `engine\bin\jage.exe` inside your `JAGE` folder.

> [!WARNING]
> An agent that writes code into your project and runs it has the rights of your user account. Connect only agents you trust. Before you let one work, keep a copy of the project, for example in git.

## What your agent can do

The server offers the commands of the editor and of `jage` as tools. You do not need their names, but your agent shows them when it works, and it may ask you before it uses one.

| You want | What the agent uses |
|---|---|
| Look at the scene | `scene.open`, `scene.tree` |
| Change it | `object.create` (use `kind=text` for 3D Text, `kind=label` for World Label or `kind=panel` for World Panel), `property.set`, `material.set`, `scene.save` |
| Write C# | its own file tools in `source/`, then `script.build` |
| Play | `play.start`, `sim.run`, `play.stop` |
| Measure signs, labels and screens | `cli.ui` with `world bench --texts 100 --tier high --json` |
| Take a picture of the game | `game.render` |
| Run your tests | `cli.script` with `test --project .` |
| Build the app | `build.run` |

The next five steps take about ten minutes. Give your agent one prompt at a time and read its answer. Agents word their answers differently and may take other tools on the way.

## Step 3: Look at the scene

```text
Open the scene main of this project and tell me what is in it.
```

The agent lists the objects of the template, among them `Camera`, `Sun`, `Cube`, `Ground`, `Walker` and `Hud`. `Walker` is the character, `Cube` is the cube that turns in the game.

## Step 4: Add a red ball

```text
Add a red ball called Ball 2 metres to the right of the cube, with its middle 1.5 metres above the ground. Save the scene.
```

The agent creates a sphere, makes a red material, gives it to the ball and saves. In your project folder you find the new file `assets/materials/Red.material.json`.

## Step 5: Make the ball bounce

```text
Make the ball bounce while the game runs. Write a C# component and a system in source/, add one test for the bounce rule in tests/, compile, then give the ball the component and save the scene.
```

The agent writes a new C# file in `source/`, adds one line to `source/Game.cs` so that the game runs the new system, and writes the test. It ends by telling you that the code compiles. [Write gameplay in C#](03-csharp-scripting.md) explains what these files do.

## Step 6: Play and take a picture

```text
Play the game for two seconds, save a picture of it as play.png in the project folder, stop, and show me the picture.
```

The picture shows your game from its camera, with the cube, your character and the red ball where its bounce has carried it. It is the file `play.png` in your project folder. If your agent cannot show pictures, open the file yourself.

## Step 7: Test and build

```text
Run the tests.
```

All tests pass: the six of the template and the new one. If the new one is missing from the list, ask the agent to put it into a class that is not `static`.

```text
Build a test version of the game for this computer and tell me where it is.
```

On a Mac the app is `builds/macos/Glimmer.app`. On Windows the program is `builds\windows\Glimmer.exe`. Start it with a double-click. A test build is for your own computer. For players, [build an app](01-quickstart.md#step-10-build-an-app-for-your-machine).

## What AGENTS.md is for

A new project holds the file `AGENTS.md`. It is the note your agent reads before it starts: where the engine's manual and reference are, which commands compile, test, play and build, how the project is laid out, and which rules its C# code follows.

Codex reads it by itself when you start it in the project folder. A current Claude Code does too, as long as there is no `CLAUDE.md` in that folder or above it. If you have one, add the line `@AGENTS.md` to a `CLAUDE.md` in the project folder.

The file is yours. Add what your game needs, for example its idea, its controls or how you want the agent to work.

## Watch the agent work in the editor

To see each change as it happens, start the editor from your project folder like this.

```sh
jage editor . --attach
```

Then give your agent `mcp`, `--attach` and `editor` as the arguments instead of `mcp`, `--project` and the folder. In Claude Code, that is these two lines.

```sh
claude mcp remove jage
claude mcp add --transport stdio jage -- jage mcp --attach editor
```

Start the editor before the agent. With `--attach` on the editor, the agent has all its tools. An editor you opened another way lets it look and change, but not compile C#, use the `jage` commands or build.

## When the agent cannot reach the engine

First run `jage mcp --project .` in your project folder. It prints nothing and waits: the engine is fine, and you end it with `Ctrl+C`. Otherwise it says what is wrong.

| What you see | What to do |
|---|---|
| Your client says that the server failed | Check the command and the folder in its settings, then start the client again |
| `no project.json in ...` | The folder is not your project folder |
| `jage` is not found | [Put jage on your PATH](01-quickstart.md#put-jage-on-your-path), or write the full path of the program |
| `no active scene` | Ask the agent to open the scene `main` |
| `lies outside the folders this MCP server may reach` | The server reaches your project only. Add `--allow` and another folder to its arguments |
| `no target to attach to` | No editor is open for `--attach`. Start it as shown above; `jage debug targets` lists the running ones |
| `is refused on this channel` | Start the editor with `jage editor . --attach` |
| A build ends with a time-out | Raise the time limit of your client, for Codex `tool_timeout_sec` |

For anything else, run `jage doctor --project .`. It lists what your machine or the project lacks, with a fix for each. [What an MCP caller reaches](../manual/14-editor.md#what-an-mcp-caller-reaches) says which folders and tools an agent gets.
