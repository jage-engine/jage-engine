---
title: Build a UI and a HUD
summary: Write a UI document with markup and a style sheet, show it with a UiDocument, update a label from C# and translate its texts.
category: user-guide
level: intermediate
minutes: 30
---

# Build a UI and a HUD

JAGE draws game UI from two files. A **markup** file lists the elements, and a **style sheet** says how they look. The markup is XML and the style sheet is a subset of CSS. If you know web layout, you know most of it.

This guide edits the HUD of the 3D game template. You add a score label, style it, update it from C# and translate the texts. You need the project from [Your first 3D game](01-quickstart.md) and a code editor.

## Step 1: Find the HUD in the template

The template already shows a HUD. Three things make it:

- `assets/ui/hud.xml`, the markup
- `assets/ui/hud.uss`, the style sheet
- the scene object `Hud`, which carries a `UiDocument` component that names both files

Select `Hud` in the **Hierarchy** and look at the `UiDocument` block in the Inspector.

![The Ui Document block of Hud with its fields Markup, Stylesheet and Sort Order and the buttons Open Markup and Open Style Sheet](pictures/04/hud-component.png)

| Field | What it does |
|---|---|
| `markup` | The `.xml` file to show. The list holds the project's files that end in `.xml`. |
| `stylesheet` | A `.uss` file that is added to the sheets the markup names. It wins at equal rank. |
| `panel_settings` | A settings file for scaling, sorting and fonts. When it is set, the scaling fields below do not count. |
| `sort_order` | The drawing order of several documents. A higher number draws on top. |
| `scale_mode` | `ScaleWithScreenSize` in the template. The UI scales with the window against a reference size. |
| `reference_width`, `reference_height` | `1280` and `720` in the template. |
| `match` | `1` means the scale follows the window height, `0` the width; a value between blends the two ratios linearly. |
| `visible` | Turn it off to hide the document and stop its input. |
| `localization`, `language` | Leave empty to follow the project's texts. See Step 7. |

You need no code to show a document. Every enabled object with a `UiDocument` shows its markup in the **Game** tab in Edit Mode and while the game runs.

The scene also contains **Subtitles**. Its `assets/ui/subtitles.xml` and `assets/ui/subtitles.uss` draw the speaker and the line of a sequence cue. See `tests/SpinTests.cs` for an example that plays `ui/welcome.sequence.json`. Find your HUD by its label so other documents can appear in any order.

## Step 2: Read the markup

Double-click `assets/ui/hud.xml` in the Project panel. It opens in your code editor with your project folder beside it. In VS Code, install the extension **XML** by Red Hat when VS Code offers it. From then on it completes the names of elements and attributes, explains them when you hover over them and underlines a name that does not exist.

![The Project panel showing the folder ui with hud.uss and hud.xml, and hud.xml selected](pictures/04/hud-files.png)

```xml
<UI xmlns="urn:jage:ui">
  <VisualElement name="root" class="root" picking="ignore">
    <Label name="title" class="title" text="Glimmer"/>
    <Label name="angle" class="value" text="0 DEGREES"/>
    <Label name="hint" class="hint plate" text="WASD MOVE · SPACE JUMP · B BOOST · V FLY · F1 CREDITS"/>
    <Button name="credits" class="credits" text="CREDITS" focusable="false"/>
    <Label name="version" class="version" text=""/>
  </VisualElement>
</UI>
```

- `<UI>` wraps every document. `xmlns="urn:jage:ui"` helps your code editor and changes nothing in the game.
- Each element has a type: `VisualElement` is a plain box, `Label` shows text, `Button` can be clicked.
- `name` is a unique name your code uses to find the element. `class` links the element to rules in the style sheet. An element can have several classes, with a space between them.
- `picking="ignore"` makes an element let clicks and touches through.

The elements you can use are `VisualElement`, `Label`, `Button`, `Image`, `TextField`, `NumberField`, `Toggle`, `Slider`, `ScrollView`, `ListView`, `Dropdown`, `ProgressBar`, `Canvas`, `InputGlyph`, `InputPrompt` and `Credits`. The command `jage ui types` lists them in a terminal.

A control you write in C# is added from code. It does not stand in a markup file.

Use `<TextField placeholder="Player name" loc="login/name"/>` to show a hint until the player types. Here `loc` translates the hint and leaves the player's name alone. An empty `NumberField` can show a hint too.

While a player types into a `TextField`, the keys of your input actions rest, so the letters do not move the character. Set `ReadsWhileTyping` on an action map whose keys must work then, for example Enter to send a chat line.

A `Template` element defines a reusable fragment, and `Instance` places it.

`Credits` is a whole credits page: the title and the people from `assets/ui/credits.json` and the line "Made with JAGE Engine" with the logo. It moves by itself until the player scrolls. Your new game shows it when you press `F1` or click **CREDITS**.

## Step 3: Read the style sheet

Open `assets/ui/hud.uss`. This is a shortened view of it.

```css
:root {
  --ink: #f3f0ff;
  --dim: #9aa0e8;
}

.root { position: absolute; left: 0; top: 0; right: 0; bottom: 0; }
.title { position: absolute; left: 0; right: 0; top: 28px; text-align: center; color: var(--dim); font-size: 28px; letter-spacing: 6px; }
.value { position: absolute; left: 0; right: 0; top: 64px; text-align: center; color: var(--ink); font-size: 64px; }
```

The style sheet reads like CSS. It has class, type and name selectors, the states `:hover`, `:active`, `:focus` and `:disabled`, descendant and child selectors, variables with `var()`, and a flexbox layout. A rule in your project's sheet wins over the engine's default look for the same property.

If a property is misspelled, the Console prints a warning with the file and line, for example `hud.uss:3: unknown declaration font-sizee: 22px`. The game leaves that one property out and shows the rest. Check the Console after every edit.

To see every mistake of your screens at once, choose **Terminal > Run Task** in VS Code and then **JAGE: check screens**. The Problems list names each unknown element, attribute, property, class and text key with its line, and a click takes you there. In a terminal, `jage ui check` in the project folder prints the same list.

VS Code treats a style sheet as CSS. It also offers CSS properties that JAGE does not have, and for a property both know it shows what CSS says about it. The check tells you when you used something JAGE does not take.

To find the object that shows a screen, right-click the `.xml` or `.uss` file in the Project panel and choose **Show in Game View**. **Open in Code Editor** stands beside it and does what a double-click does.

## Step 4: Add a score label

1. Add a line to `hud.xml`, below the `title` label.

```xml
<Label name="score" class="score" text="SCORE 0"/>
```

2. Add a rule to `hud.uss`.

```css
.score { position: absolute; right: 36px; top: 80px; color: var(--ink); font-size: 32px; font-weight: 700; }
```

A `font-weight` of 600 or more draws bold text.

3. Save both files and switch to the **Game** tab.

The score appears in the top right of the **Game** tab, below the **CREDITS** button, in Edit Mode without pressing Play. It says `SCORE 0` until you make it count in Step 5. Every save to `hud.xml`, `hud.uss` or the project's localisation files updates the **Game** tab live, while the Scene view stays clear for 3D editing. Press **Play** when you want to test input and C# scripts.

![The Game tab in Edit Mode with SCORE 0 below the CREDITS button](pictures/04/score.png)

> [!TIP]
> A style can also live inline in the markup with the attribute `style="color: #ff0000;"`. Put shared looks in the sheet and one-off changes inline.

## Step 5: Show a value from C#

A system finds the label by its name and writes a new text. The template's `HudSystem` does this for the angle. Create the script `Score` (the **+** button in the **Project** panel, see [Write gameplay in C#](03-csharp-scripting.md)) and replace its content.

```csharp
using Jage;
using Jage.Components;
using Jage.Input;
using Jage.UI;

namespace Glimmer
{
    // Counts the presses of B and shows the count in the label "score" of the Hud document.
    public sealed class ScoreSystem : ISystem
    {
        private Query _huds;
        private World _world;
        private Label? _score;
        private int _count;

        public void Declare(SystemBuilder b) => b.Name("Glimmer.score").Group(SystemGroup.Presentation).Doc("shows the B presses in the HUD");

        public void OnCreate(World world)
        {
            _world = world;
            _huds = world.Query<UiDocument>();
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (_score is not { IsAlive: true }) { _score = null; FindLabel(); }
            if (_score == null || !Keyboard.Current[Key.B].WasPressed) return;
            ++_count;
#pragma warning disable JAGE0001
            _score.Text = "SCORE " + _count;
#pragma warning restore JAGE0001
        }

        private void FindLabel()
        {
            foreach (var chunk in _huds.Chunks)
            {
                foreach (var entity in chunk.Entities)
                {
                    Document? document = EntityDocuments.Get(_world, entity);
                    if (document?.Root.Find("score") is not Label score) continue;
                    _score = score;
                    return;
                }
            }
        }

        public void OnDestroy() => _huds.Dispose();
    }
}
```

Then register it in `source/Game.cs`, below the line for `HudSystem`. The lines below the check of `Screen.Width` run only when the game has a screen. A test run has no screen and no HUD.

```csharp
if (Screen.Width <= 0) return;
game.Add(new HudSystem());
game.Add(new ScoreSystem());
game.Add(new CreditsSystem());
```

Press Play and tap `B`. The score counts up.

Three details matter.

- `EntityDocuments.Get` returns the live document of the `Hud` object. `document.Root.Find("score")` returns the element with that `name`.
- A reloaded markup or re-enabled `Hud` rebuilds its elements. That is why the system checks `IsAlive` and looks for the label again.
- Building a string allocates memory. JAGE Engine's analyser flags that in a system, so the example wraps the one allocation in `#pragma warning disable JAGE0001` and only writes the text when the score changes. Do the same in your own HUD: write a label when its value changes, not every step.

## Step 6: Add a second screen

A menu or a pause screen is another document.

1. In the **Project** panel, click **+** and choose **UI Document** (or right-click and choose **Create > UI Document**).
2. Type `Pause` and click **Create**. The editor writes `assets/ui/Pause.xml` and `assets/ui/Pause.uss`, adds the `Pause` object with a `UiDocument` naming both files, selects it and opens the **Game** tab.
3. Set `sort_order` to `10` in the `UiDocument` block, so the pause screen draws above the HUD.
4. Click **Open Markup** and **Open Style Sheet** in the Inspector (or double-click `Pause.xml` and `Pause.uss` in the Project panel) to edit them.

![The Ui Document block of Pause with Sort Order 10 and the buttons Open Markup and Open Style Sheet](pictures/04/pause.png)

A button is an element in the markup. Style its states in the sheet.

```xml
<UI xmlns="urn:jage:ui">
  <VisualElement name="root" class="root">
    <Button name="resume" class="card" text="Resume"/>
  </VisualElement>
</UI>
```

```css
.root { position: absolute; left: 0; top: 0; right: 0; bottom: 0; align-items: center; justify-content: center; }
.card { padding: 18px; background-color: #22262b; border-radius: 14px; color: #f2f3f5; font-size: 24px; }
.card:hover { background-color: #2a2f35; }
.card:active { background-color: #3a4048; }
```

The **Game** tab updates as you save each file, without leaving Edit Mode. Turn `visible` off in its `UiDocument` to hide it until your script opens it.

## Step 7: Translate the texts

An element takes its text from a **term** when it has a `loc` attribute. The terms live in the folder `localization` of your project, one file per language.

1. In the editor, open **Window > Localisation** (or open the Command Palette with `Cmd+K` / `Ctrl+K` and run `Create Localisation Tables`).
2. Leave the base language at `en` and click **Create Localisation Tables**.
3. Type `de` in **Code (de)** and `German` in **Name** and click **Add Language**.
4. Type `hud.hint` in **Term key** and `WASD MOVE · SPACE JUMP · B BOOST · V FLY · F1 CREDITS` in **Base text (en)**, then click **Add Term**.
5. In the detail pane on the right, type `WASD LAUFEN · LEERTASTE SPRINGEN · B TEMPO · V FLIEGEN · F1 CREDITS` in the `de (German)` field and click **Save Term**. Click **Validate** or **Scan Usages** to check for missing translations and references.
6. Point the label at the term in `hud.xml` (or pick it from the Inspector's term picker on fields that hold a term). The `text` stays as the fallback.

```xml
<Label name="hint" class="hint plate" loc="hud.hint" text="WASD MOVE · SPACE JUMP · B BOOST · V FLY · F1 CREDITS"/>
```

7. Save `hud.xml` and switch to the **Game** tab. The label updates live in Edit Mode with the active language; press **Play** to test runtime language switching.

![The Localisation panel with the languages en and de, the term hud.hint, its two texts and the button Save Term](pictures/04/localisation.png)

A game picks its language from the saved player choice, then from the device language, then takes the first enabled language. Your code changes it with `LocalizationManager.Current.SetLanguage("de")`, which returns `true` when the language changed.

You can also run the same steps from a terminal in your project folder. A build ships the whole `localization` folder with your game.

```sh
jage loc create localization en
jage loc add-language localization de German
jage loc set localization hud.hint en "WASD MOVE · SPACE JUMP · B BOOST · V FLY · F1 CREDITS"
jage loc set localization hud.hint de "WASD LAUFEN · LEERTASTE SPRINGEN · B TEMPO · V FLIEGEN · F1 CREDITS"
jage loc list localization
jage loc validate localization
```

## Change the look of the game

Use `jage new Northstar --framework` to try the six designs. Open
`Northstar/assets/ui/menus/menus.json` and replace the value of
`theme` with `ui/themes/fantasy.uss`. Keep the other fields. Run
`jage play Northstar`. The radar, sun or moon on the title screen is
made of UI shapes that use the same palette as the controls.

Choose Play and look for the Ready notice. Press Escape and check that
the pause screen uses the same colours. Open Options and navigate with
the keyboard. The item in the accent colour is the one Enter will activate.

To personalize the theme, change `--jage-accent` and `--jage-on-accent`
together in the chosen sheet. Check the button label against its fill.
The [game framework guide](../manual/51-framework.md) lists the six
paths and explains how to regenerate them from FigCraft.

## Add feedback during play

Create a project with `jage new Harbour --framework` or select the framework
when creating a project in the editor. Choose Play. The short Ready notice
comes from `source/Menus.cs`. Edit the accent in
the selected theme to change the bars and damage numbers.

For a repair action, keep the game's input action and target selection.
Show a hint when the player approaches the machine. Pass a localized label
and the action itself so the displayed key follows the player's bindings.

```csharp
using Jage.Framework;
using Jage.Input;

static void BeginRepair(InputAction use, string label)
{
    Hud.Current?.Interaction(use, label);
    Hud.Current?.Progress(0, label);
}

static void RepairStep(float fraction, string label, string finished)
{
    if (Hud.Current is not Hud hud) return;
    if (fraction < 1)
    {
        hud.Progress(fraction, label);
        return;
    }
    hud.Progress(-1);
    hud.Interaction(null);
    hud.Notice(finished);
}
```

Call the final step once. Opening a menu hides the HUD and preserves the
notice's remaining time. For an existing framework project, call
`Hud.Open()` when play begins. The [gameplay HUD](../manual/51-framework.md#gameplay-hud)
also supports actor labels, captions and damage numbers.

## Put text and controls in the scene

Try these in the **main** scene of a new 3D game. [Chapter 13](../manual/13-ui.md#put-a-sign-beside-a-path) gives the same steps as commands.

### Put a sign on the Cube

1. Choose **Create > World > 3D Text**. Drag the new object onto **Cube** in the Hierarchy.
2. Set its local **Position** to (0, 0, 0.756) and its local rotation to zero. Set **Text** to River Walk and **Size** to 0.2.
3. Press **Play**. The words turn with the Cube. If they disappear into its face, check that the local Z is just over 0.75.

### Give Walker a name plate

1. Select **Walker** and add the **WorldLabel** component. Set **Text** to Rowan and **Offset** to (0, 2, 0).
2. In Play, move with **WASD**. The name follows Walker. For several nearby figures, raise **Moves** so each name can try another line. Give the player the lowest **Priority** number.

### Make a screen you can press

1. Save this file as `assets/ui/monitor.xml` in your project.

```xml
<UI xmlns="urn:jage:ui">
  <Image name="feed" style="width: 512px; height: 184px; background-color: #163144"/>
  <Toggle name="closeup" text="Close view" style="height: 72px; font-size: 32px; color: white; background-color: #245c76"/>
</UI>
```

2. Choose **Create > World > World Panel**. Name it Monitor, set its **Position** to (1.6, 1.2, 1) and set **Markup** to `ui/monitor.xml`. Set **Layers** to 2. Leave **Interactive** and **Line Of Sight** on.
3. Press **Play** and click **Close view**. The checkbox changes. The space above it is for the camera picture. If the box stays still, check for a collider between you and the screen.

### Show a live camera

To use that checkbox as a zoom control, save the following as `source/MonitorSystem.cs`. The camera looks at the Cube. It sees layer 1 so the screen on layer 2 stays out of its own picture.

```csharp
using Jage;
using Jage.Components;
using Jage.Rendering;
using Jage.UI;

public sealed class MonitorSystem : ISystem
{
    private World world;
    private Query panels;
    private Entity feed;
    private RenderTexture? picture;
    private Toggle? zoom;
    private System.Action<ValueChange<bool>> changed = null!;

    public void Declare(SystemBuilder b) => b.Name("Monitor").Group(SystemGroup.Presentation).Doc("Shows a second camera on the monitor");

    public void OnCreate(World w)
    {
        world = w;
        changed = ChangeView;
        panels = w.Query<WorldPanel>();
        feed = w.Create<Transform, Camera>();
        w.Set(feed, new Transform { position = new Vec3(0, 0.8f, 4) });
        w.Set(feed, new Camera { layers = 1, fov = 52 });
        picture = new RenderTexture(1024, 368);
        Cameras.SetTarget(w, feed, picture);
    }

    public void OnUpdate(ref SystemContext ctx)
    {
        if (zoom is { IsAlive: true }) return;
        foreach (var chunk in panels.Chunks)
        foreach (var e in chunk.Entities)
        {
            var root = WorldPanels.Document(world, e).Root;
            if (root.Find("feed") is not Image image || root.Find("closeup") is not Toggle toggle) continue;
            if (!Cameras.Render(world, feed)) return;
            image.Texture = picture;
            zoom = toggle;
            zoom.OnValueChanged(changed);
            return;
        }
    }

    private void ChangeView(ValueChange<bool> change)
    {
        world.Get<Camera>(feed).fov = change.Value ? 25 : 52;
    }

    public void OnDestroy()
    {
        panels.Dispose();
        picture?.Release();
    }
}
```

In `source/Game.cs`, add `game.Add(new MonitorSystem());` just below `game.Add(new HudSystem());`. The system renders once before connecting the image. From then on the panel shows the previous camera picture. Press **Play** and click **Close view** to zoom in and out.

See [Cost of world UI](../manual/13-ui.md#cost-of-world-ui) to compare a still screen with one that changes every frame.

## Where to go next

- [Physics, audio and shipping](06-physics-audio-build.md) builds your game for players.
- [Write gameplay in C#](03-csharp-scripting.md) covers systems, components and input in depth.
- [UI documents in a scene](../manual/13-ui.md#ui-documents-in-a-scene) explains the fields of `UiDocument`.
- [UI runtime](../manual/13-ui.md) shows a small screen, tooltips, drawing and button pictures.
- [Text and localisation](../manual/12-text.md) shows how to keep and check translated texts.
- [Your first game](../manual/39-first-game.md) shows the files of a new game and how you change, test and build it.
