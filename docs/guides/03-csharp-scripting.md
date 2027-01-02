---
title: Write gameplay in C#
summary: Create a C# script, edit it in VS Code with hover help, register a system, read input and run your change in Play.
category: user-guide
level: intermediate
minutes: 35
---

# Write gameplay in C#

You write the behaviour of a JAGE Engine game in C#. The editor creates the file, opens it in VS Code with the engine's documentation on hover, compiles it when you press Play, and runs it.

This guide builds a system that lifts the template's spinning cube up and down, and lets you change the height with a key. You need the project from [Your first 3D game](01-quickstart.md) and VS Code.

A project made from **Empty project** works as well. It has no `Game.cs`, no controls file and no tests, so Steps 1, 7 and 9 only show you how the 3D template does it.

## Step 1: Learn how JAGE models a game

JAGE keeps data and behaviour apart.

- A **component** is a plain struct of values that an object carries. `Transform` is one. You declare your own.
- A **system** is a class that runs every simulation step over all objects that have certain components.
- A **game entry** is the one class that registers your systems when the game starts.

Open `source/Game.cs` in your project to see all three. It declares the component `Spinner` with the fields `degrees_per_second` and `angle`, and the system `SpinSystem` that turns every `Spinner`. The class `Game` registers the systems.

```csharp
[assembly: Game(typeof(Glimmer.Game))]

namespace Glimmer
{
    public sealed class Game : IGame
    {
        public void Setup(GameSetup game)
        {
            game.Add(new SpinSystem());
            game.Add(new WalkerControls());
            game.Add(new FigurePose());
            // a label needs a screen: the test runner and a dedicated server have none
            if (Screen.Width <= 0) return;
            game.Add(new HudSystem());
            game.Add(new CreditsSystem());
        }
    }
}
```

Your project name replaces `Glimmer` everywhere in this guide. The template steps the simulation 60 times a second.

## Step 2: Create a script

1. Open the **Project** panel with `Cmd+4` (macOS) or `Ctrl+4` (Windows).
2. Click the **+** button on its top bar and choose **C# Script**.
3. Type the name `Bob` in the **Name** field. The line below it shows the file that **Create** writes, `source/Bob.cs`.
4. Keep **Open in code editor** turned on and click **Create**, or press `Enter` in the field.

![The Project panel with the plus button at the right end of its top bar](pictures/03/project-panel.png)

The **Script Editor** panel (`Cmd+8` or `Ctrl+8`) has the same job in its **New cs** button.

A name is a valid C# identifier of at most 64 characters, not a C# keyword, and not the name of an engine type such as `Transform` or `Entity`. The line under the field tells you why a name is refused, and **Create** stays off until the name is fine.

The new file holds a component named like the script and a system named after it with `System` added. The assembly attribute at the top registers the system on Play and reload. You can leave `Game.cs` alone when you keep that attribute. A project made from **Empty project** has no `Game.cs` and needs none: the script runs there as well.

## Step 3: Open the script in VS Code

A script opens in your code editor by itself. The editor tries VS Code, Cursor, Rider, Visual Studio and Xcode in that order and takes the first one it finds. Xcode never opens a C# file.

No code editor yet? On a Mac the script opens in TextEdit. Windows asks which app to use: select **Notepad**, then **Always**. That is enough to change a value and press Play. For more, install [Visual Studio Code](https://code.visualstudio.com). It is free.

To choose a code editor yourself, open **Edit > Code Editor**. The **Console** names the program each script opened in.

![The Edit menu with Code Editor open: Automatic, the editors JAGE knows and Other Program](pictures/03/code-editor.png)

### Use another program

Zed, Sublime Text, Kate, Emacs, Neovim and any other program work too:

1. Open **Edit > Code Editor > Other Program...**.
2. Click **Browse...** and choose the program. On a Mac you can choose the app itself.
3. Check **Arguments**. The editor fills them in for the programs it knows, such as `{project} {file}:{line}:{column}` for Zed.
4. Turn on **Runs in a terminal** for a program without a window of its own. Neovim, Vim and Helix have it on already.

`{project}`, `{file}`, `{line}` and `{column}` are replaced when a script opens. Put quotation marks around an argument with spaces.

Does a script still open somewhere else? Then the program is gone or stopped with an error. The Console has one line with its path, and the **code editor** button in that line leads back to the setting.

### What VS Code gets

Before VS Code starts, the editor writes the files that make IntelliSense work:

- the project file `source/<project name>.csproj` and `Directory.Build.props`
- `cache/code/Jage.Engine.props`, which points at the engine's libraries
- `.vscode/settings.json`, which puts the engine's .NET SDK first on the path of the C# language server
- `.vscode/extensions.json`, which recommends `ms-dotnettools.csharp`, `ms-dotnettools.csdevkit` and, for screens, `redhat.vscode-xml`
- `.vscode/tasks.json`, whose task **JAGE: check screens** lists the mistakes in your screens and style sheets

A project with shaders gets the Slang extension and its settings in the same two files. [Shaders in your code editor](../manual/07-shaders.md#shaders-in-your-code-editor) shows what it does.

1. Install the recommended extensions when VS Code offers them.
2. Wait a moment for VS Code to load the project.
3. Hover over `Transform`, `SystemBuilder` or `ctx.DeltaTime`. A tooltip shows the engine's documentation. The documentation comes from the file `Jage.Runtime.xml` next to the engine's C# libraries. You set nothing up for it.

You do not need a .NET SDK of your own. The engine brings one.

Click a file once in **Window > Script Editor** to read it inside JAGE. For a picture of that panel, run this from your project folder.

```sh
jage editor . --headless --run script.show '{"file":"source/Game.cs"}' --screenshot code.png
```

To open a script again, double-click its row in the **Scripts** folder of the Project panel. Or select it in the file list of the Script Editor panel and click **Open in Code Editor**. The dropdown in that panel's toolbar chooses your code editor.

> [!NOTE]
> The file `.vscode/settings.json` names your machine's engine folder. The `.gitignore` of a new project keeps it out of your repository.

## Step 4: Write a system

Replace the whole content of `source/Bob.cs` with this code. The component `Bob` stays as the editor wrote it. What the system does with it is new.

```csharp
using Jage;
using Jage.Components;
using Jage.Input;

[assembly: GameSystem(typeof(BobSystem))]

// How long the object has been moving, in seconds.
[Component] public partial struct Bob { public float value; }

// Lifts every object with a Bob up and down. Hold B to lift it higher.
public sealed class BobSystem : ISystem
{
    private Query _bobbers;

    public void Declare(SystemBuilder b) => b.Name("Bob").Doc("lifts every object with a Bob up and down");

    public void OnCreate(World world) => _bobbers = world.Query<Bob, Transform>();

    public void OnUpdate(ref SystemContext ctx)
    {
        float height = Keyboard.Current[Key.B].IsPressed ? 0.75f : 0.25f;
        foreach (var chunk in _bobbers.Chunks)
        {
            var bobs = chunk.Get<Bob>();
            var transforms = chunk.Get<Transform>();
            for (int i = 0; i < chunk.Count; ++i)
            {
                bobs[i].value += ctx.DeltaTime;
                transforms[i].position.y = 1.5f + height * Maths.Sin(bobs[i].value * 2f);
            }
        }
    }

    public void OnDestroy() => _bobbers.Dispose();
}
```

Read it from the top.

- `Bob` is the component. Every object that carries one has a `value` of its own.
- `Declare` names the system. The name shows in profiles and lists.
- `OnCreate` builds a **query** for every object that has both a `Bob` and a `Transform`. A query is native state, so you build it once and `Dispose` it in `OnDestroy`.
- `OnUpdate` runs every step. A query hands out **chunks**, which are blocks of objects. `chunk.Get<Transform>()` is a view of one component column that you can write to. `chunk.Read<Transform>()` is the read-only view.
- `Keyboard.Current[Key.B].IsPressed` is true while you hold `B`. `WasPressed` is true for one step when the key goes down.

> [!TIP]
> `ISystem` runs on the main thread. A system that works through many objects can implement `IChunkSystem` instead: its `Execute` method runs once for each chunk on the job workers. The file that **New C# script** writes shows that form.

## Step 5: Register the system

This line of `Bob.cs` tells the engine to run the system. Keep it, save the file and go to Step 6.

```csharp
[assembly: GameSystem(typeof(BobSystem))]
```

If your project has a `Game.cs`, you can choose the order yourself with the following steps. Explicit registrations run first. The automatic registration skips a type you already added.

1. Open `source/Game.cs`.
2. Add one line to `Setup`, below the line for `FigurePose`.

```csharp
game.Add(new FigurePose());
game.Add(new BobSystem());
```

Keep it above the check of `Screen.Width`: the lines below that check run only when the game has a screen.

3. Save both files.

## Step 6: Run it

1. Go back to the editor and choose **Tools > Build Scripts**. The Console reads `compiled` when it is done, and the editor knows your component.
2. Select `Cube` in the Hierarchy, click **Add Component** in the Inspector and choose `Bob`.
3. Press **Play** (`Cmd+P` or `Ctrl+P`).
4. In the game window, the cube turns and rises and falls. Hold `B` and it rises higher. In the Inspector, watch **Bob** > **Value** count up and **Transform** > **Position** change on the Y axis.
5. Stop the game.

![The Inspector of Cube with the block Bob, its field Value, and the button Add Component below](pictures/03/component.png)

An empty project has a camera and a sun and nothing to lift yet. Create a `Cube` with **Entity > Create** before step 2. The cube there rises and falls without turning.

A Play with unchanged code reuses the last build, and the Console says `reused`. A Play after an edit compiles again, and the toolbar shows `Compiling C# for Play` while the compiler runs.

If you made a mistake, Play refuses to start. The Console shows `Play is refused` and then one entry for each line of the compiler, with the file and line number. An entry that names a file has an **open** button, which jumps to that place in your code editor.

### Change code while the game runs

The editor watches the compiled game while it plays and reloads the code when the build changes. After you change a script, run the command `Build Scripts` from the Command Palette (`Cmd+K` or `Ctrl+K`). The world stays as it is, so the cube does not jump back to its start.

To reload compiled files on demand during Play, choose **Tools > Reload Scripts** or press **Cmd+Shift+R** on macOS or **Ctrl+Shift+R** elsewhere. You can also open **Window > Script Editor** and click **Reload Scripts**. It reloads all loaded C# assemblies and dynamic C++ modules loaded by file path. Build the scripts first if you changed the source.

### Stop at a line with a debugger

1. Save your scene first. Choose **Play > Debug Code** in the editor and press **Play**. The game runs slower with Debug code.
2. Attach your code editor's .NET debugger to the process `jage`.
3. Set a breakpoint in a script. The game stops when it reaches the line.
4. Detach before you press **Play** again or want changed scripts in the running game. Attach again when the game runs.
5. Choose **Play > Debug Code** again when you are done.

If you forget to detach, **Play** and changed scripts wait. The Console says so, and both go on by themselves after the detach.

From a terminal, `jage play . --code debug` does the same. `jage play . --wait-for-debugger` also waits with the first line of your game until the debugger is attached, for a breakpoint in `Setup`. After a change, `jage script build . --code debug` compiles the scripts for a game that runs with Debug code. [Debug code](../manual/22-scripting.md#debug-code) has the steps for Rider and says what `Debug.Assert` does.

### Check that walls save work

You can skip this in a small scene. In **Game > Stats** or `RendererDebug.Stats()`, divide `occlusion_culled_triangles` by `occlusion_tested_triangles` when the latter is above zero. A healthy share rises behind walls and can fall to zero in an open view. Check that frame time falls too.

## Step 7: Read input as data

Hard-coded keys are good for a test. A game lets players rebind. The template shows the JAGE Engine way: controls are a data file, and your code asks for an action by name.

The template defines movement and camera actions alongside `Boost` in `assets/input/controls.actions.json`. This excerpt shows just the boost binding.

```json
{
  "format": "jage-input-actions",
  "version": 1,
  "name": "controls",
  "actions": [
    {
      "name": "Boost",
      "kind": "Button",
      "press_point": 0.5,
      "bindings": [
        { "path": "<Keyboard>/b" },
        { "path": "<Gamepad>/buttonWest" }
      ]
    }
  ]
}
```

`SpinSystem` loads the file in `OnCreate` and reads the action in `OnUpdate`.

```csharp
string? json = Assets.Text(Assets.FindPath("input/controls.actions.json"));
if (json != null && InputActionMap.TryParse(json, out var map, out string error))
{
    map.Enable();
    map.TryGet("Boost", out _boost);
}
// every step
bool boost = _boost != null && _boost.IsPressed;
```

Copy that pattern for your own actions. Add an action with its bindings to the file, and your code finds it by name.

## Step 8: Add your own component

A component is a `partial struct` with the attribute `[Component]`. The fields are plain values.

```csharp
[Component("Health")]
public partial struct Health
{
    public float current;
    public float maximum;
}
```

The attribute takes the name the scene file stores. JAGE Engine generates the rest of the struct for you. A component holds plain values: numbers, bools, the JAGE Engine value types such as `Vec3`, `Entity`, enums and fixed-size lists. A `string` is not allowed.

The engine's own types start at their defaults, the values the Inspector shows for a new component. Name only the fields that differ:

```csharp
// white, 800 lumen and with shadows, as every new light
world.Add(lamp, new Light { range = 25 });
```

`default(Light)` and the elements of a new array are all 0. An engine struct inside a component of your own is 0 too, unless you write `= new()` after it and give your component a constructor.

Select the object and use **Add Component** in the Inspector. The editor loads your compiled C# types in Edit Mode. Save a script in your code editor and JAGE compiles it in the background. The Inspector picks up the new fields without entering Play.

To ask for a build yourself, choose **Tools > Build Scripts** (`script.build`) or **Tools > Sync Script Components** (`script.schemas`). For a component that has yet to compile, you can also click **Load Script Types** in the Inspector.

### Run code in the editor

Make an `editor` folder next to `source`. Save this as `editor/Welcome.cs` in your C# project.

```csharp
using Jage.Editor;

[EditorExtension("Welcome")]
public sealed class Welcome : EditorExtension
{
    public override void Start(EditorContext context)
        => Jage.Log.Info("Welcome", "Editing " + context.ProjectFolder);
}
```

If the editor asks whether to trust your tools, choose Yes for this project. Look for the folder name in the Console. Change "Editing" to "Back in" and save. The new message appears when the editor replaces the old tool. Play stops the tool and Stop starts it again. The game you ship has no copy of it.

To build both projects at a terminal, run `jage script build . --editor`. Keep the new `.Editor.csproj` file with your code.

To add a command, follow [Editor commands in C#](../manual/14-editor.md#editor-commands-in-c). Choose Tools > Plant Pair or type Plant Pair in the command palette. Enter Fern and 1. Undo takes both plants back. Use `jage edit list --project .` to see your commands at the terminal.

Open **Window > Profiler** and choose **Extensions**. Find Welcome, click **Disable**, then **Enable**. The Console gets one more message. To check the same tool from a terminal, run `jage edit extension.list --project .`. If a tool throws, click its Console frame to open the line. Fix it and save to start it again.

To get from an object back to its code, click **Edit in VS Code** on the component's card in the Inspector. Your code editor opens the file at the line that declares the component. The button names the editor chosen under **Edit > Code Editor**. To keep the Inspector on one object while you select others, click the lock at the end of its tab strip (**Lock Inspector**).

### Use Welcome in another project

Build Welcome in its own project. Use the path named `editor` in the output of `jage script build . --editor` for the assembly below. Make a signing key once with `jage edit extension.keygen author="Garden Tools"`. Use your own name. Save the fingerprint and put it in place of FINGERPRINT.

```sh
jage edit extension.pack name=welcome version=1.0.0 assembly=/path/to/Tools.Editor.dll out=welcome.jageexport key=FINGERPRINT
jage edit extension.install name=welcome version=1.0.0 archive=welcome.jageexport
```

Check that the author and fingerprint match and answer Yes. You only need to do this once for this key. Run `jage edit extension.keys` to check your list. To remove an author, use `jage edit extension.forget fingerprint=FINGERPRINT`.

Open another project you trust. Allow editor extensions and look for the project's folder name in the Console. Open **Window > Profiler > Extensions** to see Welcome. Open **Window > Packages** and click **Remove** next to welcome when you finish. See [Editor packages](../manual/28-build.md#editor-packages) for sharing a tool through a feed.

### Make copies of a prefab

A prefab is an object that your game makes many times, such as a coin. Select an object, choose **Entity > Prefab > Create Prefab** and type a name, for example `Coin`. Your code then makes copies of it.

```csharp
Entity coin = world.Instantiate(Entity.Prefab("Coin"), new Vec3(2, 1, 0), Quat.Identity);
```

Write the name as you typed it. `Entity.Prefab("prefabs/Coin")` finds the same prefab. A prefab whose own name starts with `prefabs/` is not found.

The first copy also brings the prefab itself into the world, as one more object that is turned off. A query hands it out together with the copies, so skip what is turned off:

```csharp
for (int i = 0; i < chunk.Count; ++i)
{
    if (!chunk.IsEnabled(i)) continue;
    // your code for this object
}
```

### Make your first Inspector

Give a plant a ripeness slider and a button that sets it to 100. Start in the project folder. Use a scene named `main`, or substitute your own scene name in the commands.

Save this as `source/Fruit.cs`.

```csharp
using Jage;

[Component("Fruit")]
public partial struct Fruit
{
    [Range(0, 100)] public int ripe;
    public int price;
}
```

Save this as `editor/FruitInspector.cs`.

```csharp
using Jage.Editor;
using System.Text.Json.Nodes;

[InspectorSection(typeof(Fruit))]
public sealed class FruitInspector : InspectorSection
{
    public override void Build(InspectorBuilder inspector)
    {
        inspector.Group("Harvest", group =>
        {
            group.Field("ripe");
            group.Info(v => v.Component.GetProperty("ripe").GetInt32() + "% ripe");
            group.Button("Ripen", "garden.ripen", new JsonObject { ["id"] = group.Entity });
        });
    }

    [EditorCommand("garden.ripen", "Ripen Fruit")]
    public static void Ripen(EditorContext context, string id)
        => context.Apply(SceneEdit.SetProperty(id, "Fruit", "ripe", 100));
}
```

In the editor, select an object and choose **Add Component > Fruit**. Price stays on the card. Under **Harvest**, drag **Ripe** to 25. Click **Ripen**. The message reads **100% ripe**. Undo brings back 25. Undo again takes back the whole drag.

To try the same steps at a terminal, build the scripts and create a plant.

```sh
jage script build . --editor
jage edit entity.create --project . --scene main name=Plant
```

Copy the value of `created` from the answer. Replace `aaaaab` with that id on each line. If you have yet to allow your tools in this project, add `--trust-extensions` to each edit or run `jage edit extension.trust --project .` at a terminal and answer Yes.

```sh
jage edit component.add --project . --scene main id=aaaaab type=Fruit
jage edit property.set --project . --scene main id=aaaaab type=Fruit field=ripe value=25
jage edit inspector.read --project . --scene main entity=aaaaab
jage edit garden.ripen --project . --scene main id=aaaaab
jage edit inspector.read --project . --scene main entity=aaaaab
```

Look for `25% ripe` and then `100% ripe` in the answers. See [Inspector sections](../manual/14-editor.md#inspector-sections) for grouping more fields and styling a section.

### Make your first window

Build a wave planner that lays out three encounters. A button adds the three markers to your scene in one undo step. Make the `editor` folder next to `source` if you have yet to make it.

Save this as `editor/WavePlanner.cs`.

```csharp
using Jage.Editor;
using Jage.UI;

[EditorPanel("waves.planner", "Wave Planner")]
public sealed class WavePlanner : EditorPanel
{
    private static readonly string[] Waves = { "Scouts", "Ambush", "The last stand" };
    private static readonly string[] Details = {
        "00:00     4 runners", "00:20     6 runners, 2 archers", "00:45     2 guards, 1 captain"
    };
    private Label selection = null!;

    public override void Build(Element root)
    {
        StyleSheet("Waves.uss");
        root.Add(new Label("River crossing") { Name = "mission" });
        root.Add(new Label("3 waves    /    15 enemies") { Name = "summary" });
        for (int i = 0; i < Waves.Length; ++i)
        {
            var row = new Element();
            row.AddClass("wave");
            row.Add(new Label($"0{i + 1}     {Waves[i]}"));
            var details = new Label(Details[i]);
            details.AddClass("details");
            row.Add(details);
            root.Add(row);
        }
        root.Add(CommandButton("Add wave markers", "waves.place"));
        selection = new Label();
        root.Add(selection);
    }

    public override void Refresh()
        => selection.Text = $"Selected objects   {Selection.Count}";

    [EditorCommand("waves.place", "Add Wave Markers")]
    public static void Place(EditorContext context)
    {
        foreach (var wave in Waves)
            context.Apply(SceneEdit.Create(wave));
    }
}
```

Save this as `editor/Waves.uss`.

```css
#mission { font-size: var(--type-m); color: var(--fg-strong); }
#summary { color: var(--accent-fg); margin-bottom: var(--space-4); }
.wave {
    background-color: var(--bg-2);
    border-radius: var(--radius-md);
    border-left-width: var(--edge);
    border-color: var(--accent);
    padding: var(--space-5);
    margin-bottom: var(--space-4);
}
.details { color: var(--fg-dim); margin-top: var(--space-3); }
```

1. Open the **main** scene. Allow the project's editor tools when asked.
2. Choose **Window > Wave Planner**. Drag its tab to the right edge of the Scene view until the docking preview appears. Release it there, beside the Inspector.
3. Choose **Add wave markers**. Find **Scouts**, **Ambush** and **The last stand** in the Hierarchy. Select two of them and check the count in the window. Undo once to remove all three.
4. Change **River crossing** in the script and save. The tab stays beside the Inspector and shows the new title inside.

To try the same commands in a terminal, start in the project folder. Use `--trust-extensions` on each edit if you have yet to make the choice.

```sh
jage script build . --editor
jage edit panel.read --project . --scene main panel=waves.planner
jage edit waves.place --project . --scene main
```

The first answer after the build includes the labels, button and command name. The last reports three edits. To put the planner over the Scene view instead, add `PanelCorner.TopLeft` after the title in the attribute and choose the window again. See [Project windows](../manual/14-editor.md#project-windows) for saving view state.

### Turn a model in your window

Start with the **game** template. Its **main** scene has **Walker > Figure**, an object with a MeshRenderer. The id of Figure is `aaaaal` (the last letter is a lower-case L). In your own scene, use the id of the object that holds the mesh. Make the `editor` folder next to `source` if needed.

Save this as `editor/ModelStudio.cs`.

```csharp
using Jage.Editor;
using Jage.UI;
using System.Text.Json.Nodes;

[EditorPanel("studio.model", "Model Studio")]
public sealed class ModelStudio : EditorPanel
{
    public override void Build(Element root)
    {
        StyleSheet("Studio.uss");
        root.Add(new Label("Walker   /   Figure") { Name = "subject" });
        root.Add(new ModelPreview("figure", "aaaaal", 800, 720));
        root.Add(new Label("Drag the figure to orbit the camera.") { Name = "hint" });
        var views = new Element { Name = "views" };
        views.Add(View("Front", 0));
        views.Add(View("Side", 90));
        views.Add(View("Back", 180));
        views.Add(View("Reset", 25));
        root.Add(views);
    }

    private Button View(string label, int yaw) =>
        CommandButton(label, "panel.orbit", new JsonObject {
            ["panel"] = "studio.model", ["preview"] = "figure",
            ["yaw"] = yaw, ["pitch"] = 12
        });
}
```

Save this as `editor/Studio.uss`.

```css
#subject { color: var(--fg-strong); font-size: var(--type-m); margin-bottom: var(--space-4); }
#hint { color: var(--fg); margin-top: var(--space-4); margin-bottom: var(--space-4); }
#views { flex-direction: row; }
#views Button { flex-grow: 1; margin-right: var(--space-2); }
```

1. Open **main** and choose **Window > Model Studio**. Drag the tab to the right edge of the Scene view.
2. Drag the figure left, then down. The preview camera moves around the model and up. The Scene view stays put.
3. Choose **Side** to see the profile and **Reset** to return to the opening angle.

To check the same window from a terminal, run these commands in the project folder. Use `--trust-extensions` only for editor code you trust.

```sh
jage script build . --editor
jage edit panel.read --project . --trust-extensions --scene main panel=studio.model
jage editor . --trust-extensions --headless --size 1920x1080 --run window.dock '{"panel":"studio.model","beside":"viewport","edge":"right"}' --screenshot module-window.png
```

Find `figure` in the tree. Its `preview` gives the entity, size and angles. Open `module-window.png` to see the model beside the scene. To capture the profile, add `--run panel.orbit '{"panel":"studio.model","preview":"figure","yaw":90,"pitch":12}'` before `--screenshot`. See [Model previews](../manual/14-editor.md#model-previews) to follow the selection instead.

## Step 9: Run the tests

The template has seven tests in `tests/SpinTests.cs`. Run them from a terminal in the project folder.

```sh
jage script test --project .
```

`jage script build .` compiles your code without starting the game. Both commands use the engine's .NET SDK.

If your project is on GitHub, the tests can run there on every push: [Check your game on GitHub](../manual/39-first-game.md#check-your-game-on-github).

A dedicated server for another system needs no machine of that system. `jage script build . --server --platform linux` compiles the server's code for Linux on a Mac or a Windows PC. `--platform` takes `macos`, `windows` or `linux`; without it, the code is compiled for your own machine.

## Where to go next

- [Build a UI and a HUD](04-ui-and-hud.md) shows how `HudSystem` writes a value into a label.
- [Physics, audio and shipping](06-physics-audio-build.md) moves a character with `Physics.MotorStep`.
- [The script host and C# surface](../manual/22-scripting.md#c-surface) shows a component and its system, and what the main types are for.
- [IDE help](../manual/22-scripting.md#ide-help) explains how your code editor shows the engine's documentation.
- [Code editors](../manual/14-editor.md#code-editors) names the editors JAGE opens and how to choose one.
- [Play compiles the game's code](../manual/14-editor.md#play-compiles-the-games-code) shows what happens when your code has an error.
- [The first-game path](../manual/39-first-game.md) tests a change and builds the app.
