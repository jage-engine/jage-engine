# 51 - Optional game framework

## Game guide - Add a pause menu

Add a pause screen to an existing game with one document and one class.
The optional framework keeps the screen stack, keyboard focus and the previous
pause state. The UI APIs in chapter 13 work independently.

### Using the framework in an existing game

You can keep your current menus and use the framework for one screen at a time.
It handles focus, keyboard and gamepad navigation, mouse and touch input,
pause and resume, localized confirmation dialogs and settings that persist
between runs. Your game chooses which screens to open and how they look.

To explore the controls without changing your game, run these commands in a
separate folder with an installed engine.

```sh
jage new Harbour --framework
jage script build Harbour
jage play Harbour
```

Open **Options**, lower **Music volume**, go back and choose **Play**.
Pause, choose **Quit** and confirm. Start the game again to check the saved
volume. See [Your first game](39-first-game.md) for the controls and files.

In an existing project, enabling the framework makes `Jage.Framework`
available to your scripts. It leaves your startup screen and assets in place.
For example, an existing Options button can call `Settings.Open(group: "audio")`.
To add a pause screen, follow the steps below.

The development annotation bar uses the same English and German menu tables. Give the `annotate.` entries your own wording in the project language table (chapter 26, "Development annotations").

### Enable menus for one game

1. Set `"framework": true` inside the existing `settings` object of `project.json`.
2. Run `jage script build <project>` to refresh the compiler inputs and IDE properties.
3. Create `assets/ui/menus/pause.xml` with a named button.

```xml
<UI>
  <Button name="resume" text="Resume"/>
</UI>
```

Run `jage assets scan --project <project>` after adding the markup so the exported game can find it.

### Bind the resume button

Add this class to the game's source folder.

```csharp
using Jage.Framework;

[ScreenAttribute("pause", "ui/menus/pause.xml",
    Pauses = true, Overlay = true, DefaultFocus = "resume")]
public sealed class PauseScreen : Jage.Framework.Screen
{
    protected override void OnCreate() => Button("resume").Clicked += Menus.Pop;
}
```

In `IGame.Setup(GameSetup game)`, call `game.Menus.PauseScreen<PauseScreen>()`
with `using Jage.Framework;` in scope. Escape or gamepad Start opens the pause
screen on an empty stack. While a modal `Document` of the game is up, these keys
belong to it and the pause screen stays closed.

A cancel event reaches the screen after its controls.
The default answer pops it. `OnBack` can return `BackAnswer.Handled` to consume
back or `BackAnswer.Pop` to override a screen's `BackBehaviour.Ignore`.
A touch button can call `Menus.Back()` to ask the same question.

The generated game entry registers the assembly's attributed classes before
setup. Each needs a public parameterless constructor. A second class with the
same id is an error. For a screen in another assembly call
`Menus.Register<T>(game)` in setup. `game.Menus.Start<T>()` selects the initial
screen. The player opens it at the first simulation boundary if the stack is empty.

### Check the controls

| Action | Expected result |
|---|---|
| Press Escape or Start in the game | The pause screen opens with Resume focused |
| Activate Resume | The game regains its previous pause state |
| Press Escape on the menu | The top screen closes unless it handles back |

### Choose a game UI theme

In a project created with `--framework`, edit `assets/ui/menus/menus.json`.
Set `theme` to one of the following asset paths, save and start play again.
The project owns the copies under `assets/ui/themes`.

| Theme | Path | Design |
|---|---|---|
| JAGE Base | `ui/themes/base.uss` | Amber eclipse, navy surfaces and rounded buttons |
| Sci-Fi | `ui/themes/sci-fi.uss` | Radar rings, cyan accents and narrow corners |
| Fantasy | `ui/themes/fantasy.uss` | Crescent moon, gold accents and plum surfaces |
| Minimal | `ui/themes/minimal.uss` | Paper background, dark type and blue controls |
| Pixel | `ui/themes/pixel.uss` | Stepped sun, square corners and wide borders |
| Mobile | `ui/themes/mobile.uss` | Coral controls, 60 point buttons and rounded panels |

1. Keep the screen IDs, actions and `styles` entries. The theme sets the palette and metrics. The screen sheet `ui/menus/starter.uss` arranges the menu for the available space.
2. Run `jage menu validate --project . --locale en`. Check the portrait layout with `jage menu dump main --project . --size 390x844`.
3. Play the game, pause and return. Check focus and the HUD under both standard and high contrast.

The menu item under the pointer or with the focus takes the accent colour,
all others keep the row colour. Its size stays, and no frame or marker
appears beside it.
A player who wants a marker or an underline chooses it under
Accessibility, Focus marker.

The framework applies the theme to screens. For a separate document,
call `Menus.ApplyTheme(document)` once after loading the markup and its
local styles. The starter does this for the HUD and pause button. The
call succeeds without changes when there is no project theme. It returns
false for a destroyed document or a theme it cannot load.

The loading view is a reusable layout. Show it during an actual load.
Pass the progress reported by your loader, then destroy the document.
The template leaves loading and scene transitions under game control.

```csharp
var loading = new Jage.UI.Document { SortingOrder = 950 };
if (loading.Load(Assets.FindPath("ui/menus/loading.xml")) &&
    Menus.ApplyTheme(loading) && loading.Root.Find("loading-fill") is Element bar)
{
    bar.Style.Width = Length.Percent(50);
}
```

Edit the theme sheets under `assets/ui/themes` in your project. To reuse a
theme, copy its sheet into the other project's theme folder and scan the
assets. Check the main menu, loading page and HUD with the new colours.

### Replace a page of the framework

The framework brings its own pages, such as the settings, the dialogs, the boot
screens and the credits. To give one of them your own layout, put a document
with the same file name into `assets/ui/menus/` and scan the assets. For
example, `assets/ui/menus/dialog.xml` replaces the dialog page.

| File | Page | Elements it needs |
|---|---|---|
| `boot.xml` | The screens before the menu | `stage`, `logo`, `icon`, `title`, `body`, `languages`, `continue` |
| `settings.xml` | The settings screen | `tabs`, `rows`, `hint`, `apply`, `restore-group`, `restore-all`, `back` |
| `bool.xml`, `choice.xml`, `range.xml`, `text.xml` | One row of the settings screen for each kind of setting | `label`, `control` |
| `binding-key.xml` | The row of a key or button in a C# game | `label`, a `Button` named `control` |
| `binding.xml` | The same row in a C++ game | `label`, a `TextField` named `control` |
| `dialog.xml` | Questions and messages | `dimmer`, `title`, `body`, `countdown`, `answers` |
| `credits.xml` | The credits | A `Credits` element |
| `saves.xml` | Saving and loading | `title`, `rows`, `back`, `icon`, `status` |
| `lobby.xml` | The list of lobbies | `host`, `find`, `selection`, `previous`, `next`, `join`, `status`, `back` |
| `lobby-room.xml` | A lobby | `members`, `invite`, `ready`, `start`, `status`, `leave` |
| `reconnect.xml` | The page of a lost controller | `continue` |

In `binding-key.xml`, the row for a key, `control` is a `Button` with the class
`jage-settings__binding`. A C# game does not read a `binding.xml` of yours. If
you have one from an earlier version, move its layout to `binding-key.xml`.

If you only want other colours or sizes, change the theme instead.

These names are taken: a page of your own called `settings.xml` in this folder
also changes the framework's. The log of a run has one line for each replaced
page, "the project's ui/menus/dialog.xml replaces the framework's page of the
same name". You find it in `player.log`, and on the console with
`jage play . --log-level info`.

### Add settings of your own

A game with the framework has a settings screen with sound, display, controls
and accessibility. Add rows for your game, change the standard ones and name the
colours that carry a meaning in `assets/settings/settings.json`.

```json
{
  "format": "jage-settings",
  "version": 1,
  "settings": [
    {"key": "game.fov", "type": "range", "min": 60, "max": 110, "step": 5, "default": 70,
     "unit": "deg", "label": "game.fov", "hint": "game.fov.hint"},
    {"key": "game.hints", "type": "bool", "default": true},
    {"key": "game.pace", "type": "choice", "default": "calm",
     "choices": [{"value": "calm", "term": "pace.calm"}, {"value": "fast", "term": "pace.fast"}]},
    {"key": "player.name", "type": "text", "default": "", "max_length": 24}
  ],
  "standard": {
    "audio.volume.music": {"default": 80},
    "display.frame_rate": {"hidden": true}
  },
  "signals": [{"id": "danger", "label": "game.danger", "color": "#da0033"}]
}
```

| Part | What it holds |
|---|---|
| `settings` | The rows of your game. Always present, `[]` without any |
| `standard` | Changes to rows the framework brings: `default`, `order` or `hidden` |
| `signals` | Colours with a meaning. The player can choose another colour for each one |
| `difficulty` | Levels as `{"id", "label", "description"}` |
| `buses` | The volume sliders, as names of your mixer's buses |

`label`, `hint` and `term` are terms of your game's texts. Without a `label` the
term is the key itself, and without a `hint` it is the key with `.hint` behind
it, so `game.hints` above needs the terms `game.hints` and `game.hints.hint`.
`group` puts a row on a tab, `game` without it.

Read a value in code with `Settings.Range("game.fov").Value`,
`Settings.Bool("game.hints").Value`, `Settings.Choice("game.pace").Value` or
`Settings.Text("player.name").Value`, and
a colour with `Accessibility.SignalRgb("danger")`. Take the player's colour each
time you draw it, and show a shape beside it.

```sh
jage settings list --project .
jage settings set game.fov 85 --project .
```

`list` shows every row of your game, the standard ones among them with the keys
you can use under `standard`. A mistake in the file is an error that names the
row.

### Gameplay HUD

The optional `Jage.Framework` assembly includes a HUD. Games that enable
`settings.framework` can call `Hud.Open()` from gameplay without adding
a menu manifest. The same call returns the current overlay until the game
calls `Dispose()` or unloads. A project created with `--framework` calls it
when the player chooses Play. Without the option a project keeps the UI
of its template and has no dependency on this assembly.

The document sorts at 850, below the starter pause button at 900 and
screens at 1000 and above. Pointer input passes through. While any menu
is open the HUD hides and its timers stop. Screen messages and prompts
respect the panel's safe insets. Projected labels use the whole panel.
The game selects visible actors, handles occlusion and converts projected
screen pixels to top-left panel coordinates with `hud.Document.ScreenToPanel`.

| Call on the HUD | Behaviour |
|---|---|
| `NamePlate(slot, name, at, health, opacity)` | Use slots 0 to 31 for actors. Supply health and opacity from 0 to 1. Clear a slot with an empty name. |
| `OutlinedText(slot, text, at)` | Use slots 0 to 15 for independent outlined labels. Empty text hides the slot. |
| `Target(name, health, portrait)` | Show a name, clamped health bar and optional game-owned texture. An empty name clears the frame. |
| `Progress(fraction, label)` | Show a normalized bar with a percentage and an optional label. A negative fraction hides it. |
| `Notice(text, seconds)` | Show the three newest distinct messages for three seconds by default. A repeat moves to the front and renews its timer. |
| `Damage(amount, at, seconds)` | Show up to eight numbers for 0.8 seconds by default. They fade and rise unless reduced motion suppresses the rise. |
| `KeyHint(action, label, gamepad)` and `Interaction(action, label, gamepad)` | Each prompt follows the active device and live bindings. Optionally supply a separate gamepad action. Call with just null to clear. |
| `Caption(text, speaker, seconds, sound)` | Show dialogue for six seconds by default. Reduced motion skips the fades. Set `sound: true` for sound cues. Empty text clears the line. Subtitle preferences control visibility, speaker names, sound cues, size, colour and backdrop opacity. |

Pass localized strings. The game decides when an action, sound or hit
deserves a cue. Reuse an actor's slot as it moves. Submit timed messages
once per event to let them expire.

Both starters provide `assets/ui/hud/framework.xml` and `framework.uss`.
They override the assembly defaults independently. Keep the named parts
and their element types when editing the layout. The stylesheet uses the
same surface, row, ink, accent and radius tokens as framework screens.

The starter applies the selected theme over the HUD defaults. For a
standalone HUD set the tokens in its own `:root` rule. Invalid markup or a missing
required part logs a framework error and `Hud.Open()` returns null.

### Show your own page after a crash

When the last run crashed or was cut off, the next start in a window tells the player so, with the folder of
the crash records. This is not a boot step, and you do not have to add anything for it.

To ask in your own words and lead the player to your support page, take the notice over in the setup of your
first system. The start picture still stands then, so the player's own notice does not come up.

```csharp
private static async void AfterCrash()
{
    if (FatalExit.PreviousNotice.Length == 0) return;
    FatalExit.DismissPrevious();
    if (await Menus.Choose("game.crash", ["game.crash.help", "jage.back"], cancel: 1) == 0)
        Application.OpenUrl(SupportPage);
}
```

`SupportPage` is the address of your page, and `game.crash` and `game.crash.help` are two terms of your game.

`Menus.PreviousSessionEndedUnexpectedly` stays true for the whole run, also after `DismissPrevious()`.

A crash is recorded in every run. An end from outside, by the task manager or a power cut, is recorded only
for a game in a window: a run without one counts as cancelled, and the start after it finds nothing. To try
your page, play in a window, end the game from the task manager and start it again.

### Add support to General

1. Enable the framework and supply the publisher details under "Ask for permission" if you offer telemetry.
2. Add the rows once when you create the General settings page.
3. Pass the language flag and call `Reset()` when restoring defaults.

```csharp
var privacy = Jage.Framework.Privacy.Settings(general, german);
```

### Check the privacy controls

| Project and platform | Visible controls |
|---|---|
| Desktop with a player log | Copy, open folder and create support bundle |
| Configured telemetry | Crash reports and usage data |

Test the game with a fresh profile. Refuse both categories and reopen
Settings. Both should be off. The support actions still work locally.

### What the support bundle hides

The bundle hides what can point to a person, and leaves the versions readable that the engine knows. A name
that your game writes into a log line in ordinary words stays there, so do not log names.

| In the bundle | What you see |
|---|---|
| `gameVersion`, `os` and `frameworkVersion` in `support-info.json` | The game's version from your project settings, the system's version and the engine's version, as they are |
| Exactly one of these three versions in a log line, also as `v0.1.0` or `(0.1.0)` | Readable |
| Any other text of three or more numbers with dots: a date, a network address, another version | `[redacted]` |
| Mail addresses, file paths, your login name, account and password fields and quoted text | `[redacted]` |
| Numbers of seven digits or more | `[redacted]` |

Write your game's version as two or three numbers, such as `1.2`, `0.1.0` or `0.1.0-dev`. A version of four
numbers is in `support-info.json` but hidden in the log, because it looks like an address.

Crash reports and the reports a player sends hide three or more numbers with dots everywhere in their text. A
crash report names the game's and the engine's version in fields of its own, and a player's report names the
build.

### Autosave while the player moves

Use `PlatformStorage.Current.CommitAsync` for a checkpoint. Call it on the
game thread. It takes a copy of the changes, including the icon and the
bytes in each array. You can reuse the arrays as soon as the call returns.

```csharp
var storage = PlatformStorage.Current;
var changes = new Dictionary<string, byte[]?> { ["world"] = worldBytes };
var save = storage.CommitAsync("journey", changes, automatic: true);
var result = await save;
if (result == PlatformResult.Ok) ShowSaved();
```

In a frame loop, keep the task and check `save.IsCompleted` each frame
before reading `save.Result`. The game delivers results on the game thread.
Blocking that thread on the task can prevent delivery. A slow drive can
leave several copies in memory, so check the previous result before
starting another periodic save.

Check `storage.Capabilities.SupportsBackgroundCommits` when selecting a
service. If it is false, `CommitAsync` returns `NotSupported`. Use `Commit`
at a point where the game can wait. Use it also when a menu or an exit
handler needs the answer before returning. A read or blocking save waits
for earlier saves. The player finishes pending writes on suspend and exit.

## Engine reference

A game with the key absent or false uses the ordinary player and has no implicit
reference to `Jage.Framework.dll`. The project templates need no changes.

## Manifest and tools

The optional file `assets/ui/menus/menus.json` declares screens for native games
and the tools. Paths in it are relative to `assets/`. The tools inspect the file
without running game code. To make an attributed screen visible to the tools,
declare the same id and markup here. The manifest supplies the flags and styles,
the class supplies the behaviour. A different markup path for that id is an error.

```json
{
  "format": "jage-menus",
  "version": 1,
  "pause": "pause",
  "screens": [
    {
      "id": "pause",
      "markup": "ui/menus/pause.xml",
      "default_focus": "resume",
      "pauses": true,
      "overlay": true,
      "back": "pop"
    }
  ]
}
```

Optional `start` and `pause` name screens in the file. The project `theme`
stylesheet precedes each screen's `styles` array. The screen also accepts
`modal`, `allow_remote_pause`, `input_context` and a `sounds` object mapping
event names to strings. Boolean flags default to false. `back` is `pop` or
`ignore`. Ids are unique. A failed parse leaves the existing registry intact.

A screen opens as long as its markup parses. What the theme or a sheet of
`styles` holds that the engine does not understand is left out alone, with one
warning for each place (chapter 13, "A fault in a sheet"). A sheet that is not
there is one warning too, and the screen opens without it. A markup that is
missing or does not parse refuses the screen with an error that names the file
and the line.

A game whose first screen cannot open cannot be used. When a step of `boot` or
the `start` screen is refused, the run ends with exit code 30 (chapter 26,
"Fatal exit", kind `content`) and the file in its last line, in a window with
the message, and in the same way with `--headless`, `--offscreen` and
`JAGE_BATCH=1`. A dedicated server goes on with the error in its log, and the
editor's Play shows it in the Console. A frame test that pushes a broken screen
fails by that error.

A `menus.json` that does not read is one error with the file and, where the
JSON itself is broken, the line; none of its screens, its theme and its steps
are there then. The game goes on when its code opens a screen in `Setup` or
names the first one with `game.Menus.Start<T>()`, or when the file has neither a
`start` nor a `boot`. Otherwise it has no first screen at all, also with an
empty file, and the run ends with exit code 30 in the same way.
`framework.faults` checks each case.

From the project directory, or with `--project <folder>`, use these CLI and MCP commands.

```sh
jage menu list
jage menu validate --locale en
jage menu dump pause --size 1280x720 --profile desktop --locale en
```

List prints ids and markup paths. Validate loads every document and its styles,
names every part of them the engine does not understand by file and line, walks
focus navigation, checks default focus and looks up `loc` terms in the project's
localization sources. Dump prints the laid-out tree of one screen.
A validation error or an unknown screen exits with 1. An invalid argument exits
with 2. Layout defaults to 1280 by 720.

## Stack and input

`Menus.Push<T>(args)` and `Menus.Push(id, args)` open a new instance.
`Replace` swaps the top, `PopTo` returns to the nearest matching entry,
`Pop` removes one and `Clear` closes all. Read `Top` for the current id,
`Depth` and `IsOpen` for the stack state. `Changed` fires after each mutation.

For a screen that returns a value, `Menus.Push<Picker, int>()` returns a
`Task<int>`. Calling `Menus.Pop(42)` closes that screen and completes the
task after the stack change. A different result type leaves the screen open.
Back, clear or an ordinary pop cancels the task when no result was supplied.

Register gameplay action maps in `Menus.GameMaps` before opening the first menu.
The framework disables enabled maps on entry, restores those maps on close and
restores the previous cursor lock and visibility. Screen panels use sorting
orders 1000 to 1999. An overlay or modal leaves the covered screen visible.
An opaque screen hides it. Only the top receives menu input.

The lifetime of a screen runs from `OnCreate` to `OnExit`. `OnEnter(args)`
runs after initial focus. `OnCovered` preserves the instance and its last
focus. `OnRevealed` sees that focus restored or, if unavailable, the default
or first reachable element. Use `Document`, `Root`, `Find<T>(name)` and
`Button(name)` within that lifetime. Stack changes requested inside callbacks
run in order after the current operation. A missing screen or unreadable
document leaves the previous top in place.

## Native host and pause

`engine/framework` builds the native library `jage_framework` (CMake alias `jage::framework`).
Include `jage/framework/menu_stack.hpp` for a standalone `MenuStack` with
a `MenuHost` that creates and releases documents. Install a parsed
`MenuManifest` or call `register_screen` with a `ScreenDesc` and its handler.
The linked player adapter `jage::framework_bindings` exposes the project's
`jage::framework::menus()` and `pause_requests()` in `jage/framework/runtime.hpp`.
Both return null outside an enabled project. C++ and C# use the same stack.
`dump()` reports visibility, saved focus and granted pause per entry.
A reload of the code closes the open screens and opens the registered ones again
at the next boundary, the lowest first, with the new code's handlers. A game
that had not reached its first screen starts again at the first step of `boot`.
An open dialog or settings page is not opened again: what asked for it is gone.
The profiler records `framework.menu` and `menu.depth`. The scene probe is
`jage test-scene --headless --subsystem framework`.

A screen with `pauses` holds one request until exit. A separate owner can
acquire a token with `PauseRequests::acquire(reason)` and release just that token.
At each simulation boundary the host applies the count with `Simulation::pause`
and preserves an existing pause. A host with a Pause of its own, as the editor's
toolbar, sets and reads it with `bindings::host_pause` and `host_paused`
(`PauseRequests::pause_beside`): it is what the simulation goes back to when the
last request is released. Connected remote peers refuse pause unless
a request explicitly allows it. Read `Menus.PauseHonoured` after the boundary.
Presentation continues while paused. Menu entries stay outside the world.
The recorder stores game inputs by simulation step. The `framework.pause`
test compares 100 steps with ten inputs, with and without 50 paused frames,
and replays the recording against the same world hash.

## Dialogs and answers

An enabled project can open a modal screen without supplying markup. Pass
localization keys for the title, optional body and button captions. For example,
a handler for a Delete button can await the answer and check the slot again
before it removes the save.

```csharp
bool delete = await Menus.Confirm("save.delete.title", body: "save.delete.body",
    confirm: "save.delete", cancel: "save.keep", destructive: true);
```

A confirmation returns true for the first answer. A destructive confirmation
puts Cancel first on screen and focuses it. Pass `seconds: 15` for a visible
countdown with the same safe focus. Back and expiry return false.
`await Menus.Message("game.saved")` returns true for OK and false for Back.
`await Menus.Choose("game.route", ["game.river", "game.hill"])` returns
the zero-based answer. Supply one to four keys. Back returns `cancel`, by
default -1. A destructive or timed choice needs a valid cancel index.

The dimmer covers the display including the insets. The panel stays inside
the safe rectangle. While covered, the document below keeps its drawing
but loses input. After removal the caller sees the restored stack and focus.
The countdown runs on presentation time even when the game is paused.
The C++ equivalents in `jage/framework/dialogs.hpp` take a `MenuStack&`,
a `Dialog` and an answer callback. The return value reports whether the
request was accepted.

## Boot screens and game sessions

### Show the first menu after the notices

Add a `boot` array to `assets/ui/menus/menus.json`. Its steps run in order on
an empty stack before `start`. The two image paths below are relative to
`assets/`. Supply your artwork and the legal text, then run `jage assets scan`
and `jage menu validate` in the project. The validator checks the image paths,
unique step ids, timing and whether each step can end.

```json
{
  "format": "jage-menus",
  "version": 1,
  "narrate": true,
  "boot": [
    {"kind": "studio", "image": "ui/studio.png", "alt": "Harbour Studio"},
    {"kind": "game", "image": "ui/title.png", "alt": "The Crossing"},
    {"kind": "legal", "text": "game.copyright"},
    {"kind": "photosensitivity"},
    {"kind": "autosave"},
    {"kind": "language"}
  ],
  "start": "main",
  "screens": [{"id": "main", "markup": "ui/menus/main.xml"}]
}
```

| Kind | Presentation | Default timing in seconds |
|---|---|---|
| `studio` | Centred image at 40 percent of the viewport width, aspect preserved | Skip or end at 3 |
| `game` | Image fitted into a box up to 1200 by 600 | Skip or end at 3 |
| `legal` | Legal heading and the project's `text` | Continue after 1 |
| `photosensitivity` | Full warning in the current language | Continue after 3 |
| `autosave` | Saving symbol and instruction | Continue after 2 |
| `language` | Enabled languages by native name, current language focused | Choose after 0.5 |
| `notice` | A project `title` and `text` | Continue immediately |

The text, title and image alt text accept a term or literal text. The player
uses system speech for start screens only when `narrate` is true and no
screen reader runs. A running screen reader reads each screen itself, so a
player hears it once. Both read image alt text and the full notices. Without
a reader and without `narrate` a start screen is silent, on every platform.
On Windows a player who uses Narrator may hear a start screen twice with
`narrate` on, because Narrator does not report itself and silence would shut
that player out.
The language step skips an existing choice. A selection updates the open
documents and preferences, including the `language.code` setting when present.

Each step defaults to its kind as `id`. Give repeated kinds distinct ids.
Set `first` to true for a notice seen once. The player remembers a completed
step under `jage.boot/<id>`. Set `minimum` for the earliest press, `duration`
for automatic advance (zero waits for input), and `skippable` to false for
a timed step that must run to the end. Language always requires a choice.
The `fade` time defaults to 0.5 seconds, zero with reduced motion.
Submit, Back, gamepad Start or a tap advances a skippable step.
Back leaves the language question open.

For a code-defined sequence, select the start screen in setup and call
`Menus.RunBoot([new("legal") { Text = "game.copyright" }], narrate: true)`.
It returns whether the sequence started, which needs an empty stack. A step it
cannot read, of an unknown kind for one, is left out with one warning that names
its index, its kind and what is wrong, and the others run in their order: a
mistake in one step never takes the light warning off the start. In `menus.json`
the same mistake is an error of the file, with the same words. Native callers use
`run_boot` and `BootOptions` in `jage/framework/session.hpp`. The completion callback runs
after the last step closes. `Menus.TopDocument` is valid until the screen exits.

### Save and load from the pause menu

Keep the store open for the lifetime of the menus. The game supplies the
snapshot, how to apply a load and whether abandoning progress needs a question.
For example, given the game's `Capture`, `Apply` and `Changed` methods and an
open `KeyValueStore` called `store`, bind two buttons in a pause screen.

```csharp
var saves = new Saves(store, manualSlots: 8, autosaveSlots: 3, platformBudget: true);
var pages = new SaveMenus(saves, Capture, Apply, Changed);
Button("save").Clicked += () => pages.OpenSave();
Button("load").Clicked += () => pages.OpenLoad();
```

`Capture()` returns `SaveData` or null on failure. `Apply(SaveData)` returns
true once the world has accepted the state. A false result keeps the load page
open. A load holds the save guard through the call. For streaming, acquire
another `saves.Guard(reason)` in Apply and dispose it when streaming finishes.
`Changed()` returns true for unsaved progress. The optional fourth callback
`merge(mine, stored)` returns a combined snapshot or null to leave a conflict
open. In C++ pass a `SaveMenuGame` and the game's own `SaveSystem` to
`open_saves` in `jage/framework/save_menus.hpp`.

The save page offers manual slots and quicksave. An occupied row asks before
writing. The load page shows occupied slots of all kinds, newest first,
including the autosave ring populated by `saves.Autosave(data, "checkpoint")`.
Continue calling `saves.Tick(playSeconds)` for queued saves. A guard refuses a
manual save or quicksave and shows its reason. Chapter 33 covers storage,
write limits, migration and the last good copy.

Use Delete next to a row, R on the keyboard or the north gamepad button to
request deletion. Back cancels a destructive question. A changed generation
offers Cancel, keep the current game, keep the stored copy and, with a merge
callback, merge both. Check the result in the refreshed list. A stale delete
leaves the newer copy intact. The status symbol confirms a successful write.

### Controller loss and the previous run

The player watches the last used pad. Key presses, mouse buttons, scrolling
and touch switch away from it. Mouse motion alone keeps the watch.
A disconnect opens a modal reconnect screen that holds its own pause request.
Remote peers retain the normal pause policy. Connecting another pad, Back or
Continue dismisses the prompt. Use `Menus.WatchController(false)` when leaving
gameplay and `Menus.WatchController(true, whilePaused: true, delaySeconds: 1)`
to watch through pauses with a one second grace period. The default delay is
zero and an existing pause suppresses the prompt. Native hosts can pass
`controller_input()` to `ControllerWatch::update`. It reads a gamepad snapshot
so a game thread can sample connection and axis state between polls.

A desktop player in a window holds a file in `crashes` beside its log until
clean shutdown (chapter 26, "After a crash"). On an unclean restart the
player logs the last 30 lines from `player-prev.log` and shows one notice
with the folder of the crash records, even with no configured boot steps.
There the framework uses the player's finding and leaves the notice to the
player. A native host can use `PreviousSession` with `BootOptions` to manage
its own marker and notice.
`Menus.PreviousSessionEndedUnexpectedly` stays true for the interrupted
session's next run even after `FatalExit.DismissPrevious()`.
Editor play and targets where ordinary suspension can terminate the process
skip this check. The notice sends no data.

## Settings screen and custom controls

`Settings.Open()` builds a screen from the visible registry rows.
`Settings.Open(group: "audio")` selects that tab if available. A native game
calls `open_settings(stack, "audio")` from `jage/framework/settings_screen.hpp`.
The player binds its registry to the stack. A standalone host calls
`stack.bind(&registry)` and keeps the registry alive through the stack's lifetime.

There is one tab per non-empty group. Tab or the shoulder buttons switch
groups. Down from a tab selects the first control. Up and Down follow the
row order and scroll the focused control into view. The focused row shows its hint. Left and Right move by one step
on a slider or change a choice or toggle. A binding row shows its control as
the player knows it and listens for a new one when activated (below,
"Binding rows"). Restore defaults for the tab or for all groups asks for
confirmation. Live changes take effect immediately. Apply appears for
unconfirmed edits. Restart rows carry a note. A disabled control shows its reason there. Back discards unconfirmed
edits and saves the other changes.

To lay out your own screen use the same registry keys and matching types.

```xml
<UI>
  <Slider bind="settings:game.fov" sound-change="ui/tick"/>
  <Toggle bind="settings:game.clock"/>
  <Dropdown bind="settings:game.level"/>
  <TextField bind="settings:controls.jump"/>
  <TextField bind="settings:player.name"/>
</UI>
```

In a layout of your own a binding is a `TextField` that accepts a control path
on commit, or a `Button` with the class `jage-settings__binding`, which the
framework fills and listens on while the built-in screen is open.
An invalid edit restores the registry value. A control for a hidden setting is
hidden too. A custom Apply button calls `Settings.Apply()`. The stack saves
when a document with bound controls closes.

### Theme, templates and terms

The optional library embeds the files in `engine/framework/assets`, including
the `jage.framework` localization source. Keep one term per line or use
indented JSON. The build splits the files at line breaks so that each literal
fits the Windows compiler. Exported games get the same assets.
Project sources have priority. Supply labels, hints and choice terms for
project rows, and `jage.group.<group>` for a new tab. Changing the language
refreshes open screens. Check the engine source from the repository root
with `jage loc validate engine/framework/assets/loc`.

Use the manifest's `theme` sheet to change `--jage-surface`, `--jage-row`,
`--jage-ink`, `--jage-muted`, `--jage-accent` and `--jage-radius` on
`:root`, or target `.jage-settings__row` and `.jage-menu__button`.
To replace the structure, supply a file of the same name under
`assets/ui/menus/` (every page and its elements: "Replace a page of the
framework" above). The first open of such a page in a run is one Info line
that names the file; `menu.uss` is no such page, the framework's own sheet
always applies first (`framework.quiet`). In a row's page too, what the engine
does not understand is one warning with the file and the line, and the screen
opens without it. Keep the following element names.

| File | Elements used by the framework |
|---|---|
| `dialog.xml` | `dimmer`, `title`, `body`, `countdown`, `answers` |
| `settings.xml` | `tabs`, `rows`, `hint`, `apply`, `restore-group`, `restore-all`, `back` with `navigation="back"` |
| `bool.xml`, `choice.xml`, `range.xml`, `text.xml`, `binding.xml` | One root with `label` and `control` of the matching type. Optional `note` shows the restart message and `value` shows a toggle or slider value. |
| `binding-key.xml` | The binding row of a C# game: `label` and a `Button` named `control` with the class `jage-settings__binding`. A C# game does not read the project's `binding.xml`. A C++ game without a presenter gets `binding.xml` with its `TextField`. |

### Credits page

Every game has a credits page. Put the names into `assets/ui/credits.json` and
open the page from a button of the main menu.

```csharp
using Jage.Framework;

[ScreenAttribute("main", "ui/menus/main.xml")]
public sealed class MainMenu : Jage.Framework.Screen
{
    protected override void OnCreate() => Button("credits").Clicked += () => Credits.Open();
}
```

`Credits.Open()` pushes the screen `jage.credits`. Native games call
`open_credits(stack)` from `jage/framework/credits.hpp`. The page shows the
title and the people of the game and "Made with JAGE Engine" with the logo. Its
content is the element `<Credits>`. Chapter 13, "Credits" has the file format,
the movement and the classes.

The page fills the screen and moves by itself until the player scrolls it. With
the setting `accessibility.reduced_motion` it stays still. Back closes the page.
Its hint row takes the height of the prompt at the chosen text size. The
credits leave five percent of the screen width clear on each side. Long
lines wrap within those margins and fade out above the row, so Back stays
clear as the names scroll past. The narrator reads the whole page when it
opens. The page uses the `--jage-*` colours of the menus, so your `theme`
changes it with them.
To change the structure, supply `assets/ui/menus/credits.xml` with a
`Credits` element. `jage menu dump jage.credits` prints the page and
`jage menu validate` checks it together with your names.

### Transitions and feedback

The root receives `jage-screen--entering`, `jage-screen--covered`,
`jage-screen--revealing` and `jage-screen--exiting`. For example, put
`transition: opacity 150ms` on `:root` and `opacity: 0` on
`.jage-screen--exiting`. Exit holds the document and pause request through
the last root transition. Without a duration it releases both in the same
call. A screen can override `EnterTransition()` or `ExitTransition()` to
return a `Task`. A native descriptor has `transition_pending`. The setting
`accessibility.reduced_motion` gives the root `jage-reduced-motion`, so
styles change immediately and the stack skips the wait.

The six cues are `move`, `tick`, `open`, `back`, `confirm` and `error`.
One cue wins per frame, with error highest and move lowest. The default 2D
sounds play through the interface bus even during pause. Set
`Menus.Sounds.Confirm = "ui/accept"` to select a project group, or use
`"none"` for silence. A screen's manifest `sounds` object overrides the
project. An element's `sound-<cue>` overrides the screen, and theme properties `sound-focus`,
`sound-confirm` and `sound-cancel` feed `move`, `confirm` and `back` (`Document`
playback is disabled on framework documents so `Feedback` stays the sole cue owner;
`sound-press` does not play and `Toggle`, `Slider` and `Dropdown` changes keep `tick`).
Buttons also accept `sound-click` and sliders `sound-change`. With `controls.vibration` enabled,
confirm and error pulse the active gamepad for 65 and 140 ms respectively.

## Accessibility in a framework game

Open the Accessibility tab with `Settings.Open("accessibility")`. Sound,
subtitles, camera and input options live beside the controls they affect.
A row uses the same profile defaults, reset, change events, persistence and
`jage settings` commands as the other standard rows. Override a row with
`standard` in the settings file. A hidden row does not apply its saved value.

### Narration from the first screen

Framework screens announce their heading, body, focused control, role,
value and hint through the system reader. Focus changes, edits, tab
changes, new pages, notices and returning from a dialog update that
announcement. An unchanged frame stays quiet. Use named controls and
give informative images an `alt` term. Mark a heading or a changing status
line explicitly. For example, a studio screen can use this markup.

```xml
<UI>
  <Image name="studio" alt="harbour.studio"/>
  <Label role="heading" loc="harbour.title"/>
  <Label name="notice" role="notice" loc="harbour.warning"/>
  <Button name="continue" loc="harbour.continue"/>
</UI>
```

Use `ScreenReader.Announce(localizedText)` for a loading screen or a notice
outside the stack. The OS controls its own voice. The bridges use VoiceOver
announcements on Apple systems, UI Automation notifications on Windows and
a live region in the Android activity for TalkBack. Other hosts can set
`stack.reader_events.speak` to their own reader. In C++,
`reader_tree(document, registry)` returns the visible nodes with the same
IDs as the menu focus graph. An element with
`role="document"` that takes the focus, such as the credits page, adds nothing:
its lines are read as the screen's text. Passwords stay out of the text. Test a release
with the actual reader on each target, including the first boot screen.

What counts as a running reader: VoiceOver switched on, a program that listens
to UI Automation on Windows, TalkBack or another reader with touch exploration
on Android. Android is asked with the first menu frame and then once a second,
so a reader that starts beside an open menu is heard within a second
(`framework.accessibility`). Without one the framework says nothing and starts no voice, so
`jage play . --frames 90 --fail-on warning` can be a game's gate.

### Text, contrast and focus

| Key | Effect on the open menu |
|---|---|
| `accessibility.text_size` | 100, 125, 150 or 175 percent. Reading text starts at 22 layout pixels and reaches at least 38 at 1080p and 76 at 2160p at the largest step. |
| `accessibility.contrast` | Standard preserves the theme. High draws white text on a dark surface for at least 4.5 to 1. Maximum uses white on black, at least 7 to 1, opaque backgrounds and a marker. |
| `accessibility.opaque` | Hide the scene behind the menu at any contrast level. Handheld and console profiles always use opaque backdrops and a minimum of 23 pixels before scaling. The platform adapter or `SteamDeck=1` selects handheld. |
| `accessibility.focus` | Off, marker or underline; off by default, so colour alone shows the focused item. High contrast keeps a frame around it, maximum contrast the marker. Disabled controls retain a strike and selected cells an underline. |
| `accessibility.reduced_motion` | Removes menu transitions and the glide after a finger leaves a scroll view. |

For a custom HUD use `Accessibility.FontPixels(22)`, `Contrast` and `Opaque`.
The stack sets `jage-high`, `jage-maximum`, `jage-opaque`, `jage-handheld`,
`jage-focus-marker` and `jage-focus-underline` on the root as applicable.
Check wrapping and scrolling at the largest size in every language.

### Sound, subtitles and camera

Submit on a volume slider or tap its caption to mute that bus. Adjusting
the slider clears mute. The seven standard IDs are `master`, `music`,
`effects`, `ambience`, `voice`, `narration` and `interface`. Define the buses
the game uses in its mixer. `Accessibility.AudibleGain("narration")` gives
the gain for game speech including mute. `audio.mono` folds the mix into
both front speakers. `audio.speakers` appears on six or eight channel
outputs, offers stereo and 5.1 plus 7.1 on eight channels, and is inactive
while mono is on.

`subtitles.enabled`, `speaker`, `size`, `opacity`, `color` and `captions`
share the `subtitles.` prefix. The preview follows the independent 50 to
200 percent scale, speaker label, white, yellow, cyan or green text,
black background opacity from 0 to 100 and sound captions. High contrast
forces white on solid black. Read `Accessibility.Subtitles` for the
dialogue presenter. Sound captions also work with dialogue subtitles off.

Read `Accessibility.Camera` at startup and on `Settings.Changed`. Multiply
shake and bob by the corresponding factors, including zero, and turn speed
by Speed (0.1 to 2). Respect Blur, AutoCamera and ReduceMotion. The keys
are `display.shake`, `display.bob`, `display.camera_speed`, `display.blur`
and `display.auto_camera` plus the motion setting above.

### Game choices and input timing

A project declares its levels, signals and actions with input assists in
`assets/settings/settings.json`. Use stable IDs and project terms.

```json
{
  "format": "jage-settings",
  "version": 1,
  "settings": [],
  "difficulty": [
    {"id": "calm", "label": "game.calm", "description": "game.no_storms"},
    {"id": "rough", "label": "game.rough", "description": "game.daily_storms"}
  ],
  "signals": [{"id": "danger", "label": "game.danger", "color": "#da0033"}],
  "timing": [{"id": "row", "label": "game.row", "mash": true, "hold": true}],
  "standard": {"game.difficulty": {"default": "rough"}}
}
```

`Accessibility.Difficulty` returns the selected ID. Its description
follows focus, hover and the current value in `settings get game.difficulty`.
The replay records this setting. Add individual assists as ordinary game
rows. Use `Accessibility.SignalRgb("danger")` with a shape or icon. Each
signal offers its original color and eight named swatches. An unknown
signal returns -1.

Create one `new InputTiming("row")` per declared action. Call
`timing.Sample(action, seconds, paused)` once per input frame. Check
`timing.Held` for a hold or `timing.Presses(1) >= 8` for eight presses in
one second. `Reset()` starts a fresh count. A zero window counts all
presses since reset. The rolling history covers ten seconds. Holding
adds ten presses per second, including across long frames. Toggling
latches until the next press or pause. `controls.hold_mash` and
`controls.toggle_hold` are global. Append the action ID for a choice of
global, on or off. `controls.reduce_vibration` halves both rumble motors.

Check `Accessibility.KeyboardOnlyIssues()` after registering maps. Bind
buttons to keys and axes to pairs of keys. `Accessibility.Listen(action, slot)`
uses `controls.listen_time`, unlimited by default or 5, 10 or 30 seconds.
Cancel with Escape, gamepad Start or the operation's Cancel method.
The display safety prompt retains its revert timer. On the settings
screen click either half of a choice, right-click to go back one step,
swipe horizontally to step, drag a slider or scroll vertically by touch.

The C++ equivalents live in `jage/framework/accessibility.hpp`.
`framework.accessibility` tests the native menu and mixer.
`framework.standard_game` checks the same choices in an opted-in game.

The game owns its difficulty effects, save availability, spatial mix and
direction cues, HUD, dialogue, gameplay controls and any timed sequences.
Narrated menus alone do not establish play without vision. A chat system
supplies its own voice and transcription. Claim store features only after
checking these paths in the complete game.

## Game settings

Set `settings.framework` to true in `project.json`. A project can declare rows
in `assets/settings/settings.json`, in game code or in both. Each key has one
declaration. Use the file when tools should see the setting without starting
the game. This example defines two rows.

```json
{
  "format": "jage-settings",
  "version": 1,
  "settings": [
    {
      "key": "game.fov", "type": "range", "group": "game", "order": 10,
      "min": 60, "max": 110, "step": 5, "unit": "deg",
      "default": 70, "defaults": { "phone": 65 },
      "label": "game.fov", "hint": "game.fov.hint"
    },
    {
      "key": "controls.raw", "type": "bool", "group": "controls",
      "default": true, "profiles": ["desktop"], "apply": "confirm"
    }
  ]
}
```

Keys and groups use ASCII letters, digits, dot, underscore and hyphen.
The group defaults to `game`. The label term defaults to the key and the hint
term to the key plus `.hint`. Rows sort by group, integer order (zero when
omitted), then key. A group with no visible rows needs no tab. The framework
uses the adapter's `desktop`, `handheld`, `phone` or `console` profile.
A matching entry in `defaults` replaces `default`. The `profiles` and
`platforms` lists each allow any of their entries. Every named `capabilities`
entry must be available on the adapter. An empty list imposes no restriction.
A row with `hidden: true` or an unmet requirement skips loading and applying,
keeps its stored value intact and refuses edits.

| Type | Declaration and accepted values |
|---|---|
| `bool` | `true` or `false` |
| `range` | Finite numbers from `min` through `max`, in increments of positive `step` from `min`. Optional `unit` is display text. |
| `choice` | Ordered `choices` such as `[{"value":"low","term":"level.low"},{"value":"high","term":"level.high"}]`. Use the stable value for the default and edits. |
| `binding` | `map`, `action`, zero-based `slot` and `device`, for example `"Keyboard"`. Use a control path such as `"<Keyboard>/space"` from that device. |
| `text` | One line of text. Optional `max_length` is the most characters its field takes. The value changes when the player confirms the field or leaves it. |

### Typed handles and changes

Read declared values by key. To register a game setting during `IGame.Setup`,
supply its default and type-specific parameters. Keep the handle for the
lifetime of the game unit.

```csharp
var fov = Settings.Range("game.fov");
var showClock = Settings.Bool("game.clock", false, visible: Visible.On(UiProfile.Desktop));
var level = Settings.Choice("game.level", "normal", ["easy", "normal"], affectsSimulation: true);
var jump = Settings.Binding("controls.jump", "play", "Jump", 0, "Keyboard", "<Keyboard>/space");
fov.Changed += value => Log.Info("game", $"Field of view {value}");
if (!fov.Set(85)) Log.Error("game", Settings.LastError);
```

Use `Jage.Framework` for `Settings`. A choice can also take an enum default
and derive its terms from the key and member names. A lookup with
`Settings.Choice<Level>("game.level")` requires each declared choice to
match a member name of `Level`, including case. The handles are
`BoolSetting`, `RangeSetting` (double), `ChoiceSetting<T>`, `TextSetting` and
`BindingSetting` (string). `Settings.Text("player.name", "", 24)` registers a
line of text of up to 24 characters. Read `Valid`, `Visible`, `Default` and `Value`.
The default of a graphics row follows the quality tier, and a handle names the
new one by the next frame. Only changes cross the native boundary after lookup.
Reading `Value` allocates zero managed bytes.
A refused `Set` leaves the value intact and gives the reason in `LastError`.
Subscribe to a handle's `Changed` for the value or to
`Settings.Group("game").Changed` or `Settings.Changed` for the changed key.

| File `apply` | C# | When the apply function runs |
|---|---|---|
| `live` (default) | `Apply.Live` | At load and on each change |
| `confirm` | `Apply.OnConfirm` | At load and when `Settings.Apply()` commits the pending edit |
| `restart` | `Apply.AtRestart` | At load. Saving changes the next start. |

Supply `onApply` when registering a row. `Settings.HasPending` reports
unconfirmed edits. `Settings.Revert()` discards them. After the user confirms
a reset, use `handle.Reset()`, `Settings.ResetGroup("game")` or
`Settings.ResetAll()`. The same apply rules hold for resets. For `graphics.tier`
a reset lets the game choose again, while `Set(Default)` saves that tier as the
player's choice.
Use `Settings.Save()` when the screen closes. Apply and game shutdown also
save. Saving leaves unconfirmed edits out.

### Native registry and storage

Include `jage/framework/settings.hpp` and register a static `SettingDesc`
with `JAGE_SETTING(desc)` or call `Settings::add`. Query the enabled game
through `jage::framework::settings()` in `jage/framework/runtime.hpp`.
`rows()` returns visible rows, `rows(true)` includes hidden ones.
`get` returns the typed variant, with a choice represented by its index.
Use `set_value` for a typed change or `set` for text. Both report a reason
on refusal. A duplicate names both declaration sources.

The player loads the file and preferences before game setup and playback.
Each visible setting registered by code loads as it is added. Only departures
from the active default occupy `settings/<key>` in preferences, as invariant
text. An invalid stored value raises one warning at load and uses the default.
Unknown keys survive a save. Binding slots share the action maps' override
document under `settings/controls.bindings` (chapter 22). That key is reserved.
Mark a gameplay input with `affects_simulation: true` to record its applied
value and changes by step. A replay uses the recorded values and restores the
player's selection when it closes (chapter 17).

### Settings commands

```sh
jage settings list --project Harbour --profile phone --json
jage settings set game.fov 85 --project Harbour
jage settings get game.fov --project Harbour --json
jage settings reset game.fov --project Harbour
jage settings list --session editor --json
```

The project defaults to the current folder. The tools use the player product
name, falling back to the project name. List includes the type, resolved
default, current value and visibility. Set and reset validate and save. What the
first start's check or the hardware test saved in graphics.json stays as it was.
To inspect code registrations and edit a running game, start the editor
with `--attach`, enter Play Mode and pass its target name, PID or discovery
file to `--session` (chapter 44). The MCP twin `cli.settings` accepts the same
arguments. Inside the attached session use `--session` without a target.
Its result includes the command's `output` alongside `exit_code`.

The profiler zone is `framework.settings`. The `framework/settings` scene probe
checks pending changes and revert. The suites `framework.settings` and
`framework.settings_game` exercise the registry, recording, player startup,
managed reads, persistence and editor attachment.

`--session` waits 2 s for each answer of the attach handshake, and the editor
answers between two frames. Its first frames after a play start can take
seconds on a slow machine, so when the session took the connection and did not
answer, the command says on stderr that it waits, and asks once more with 60 s
for each answer; the settings reply has 60 s too. A session that is gone, or
refuses, fails at once. `framework.settings_game` stops the editor, waits for
that line, lets it run again and expects the answer (macOS and Linux).

## Voice chat in the audio menu

For a desktop co-op game add `"voice_chat": true` beside `"settings"` in `assets/settings/settings.json`. This adds the input device, talk mode, activity threshold and self mute to Audio. The keys are `audio.chat.device`, `audio.chat.input` (`push` or `activity`), `audio.chat.threshold` (percent of full scale) and `audio.chat.mute`. Choosing a microphone starts no recording until the player joins voice with microphone access.

Give each player a stable local `VoiceSpeaker.seat` from 1 through 4. The rows `audio.chat.player1` through `audio.chat.player4` scale those speakers by 0 to 100 percent. The toggles `audio.chat.mute1` through `audio.chat.mute4` preserve the volume while muted. Assign seats locally so a remote player cannot change the listener's preferences. Use the standard settings commands and MCP `cli.settings` for the same rows. The menu has four seats regardless of lobby size. For additional players, leave `seat` at zero and set their local `VoiceSpeaker.volume` and `mute` directly.

Add a `Jage.Framework.SpeakingIndicator` to the HUD for each speaker. It is a label that starts hidden. Pass a display name and connection ID, or omit the ID for the local player. Refresh after advancing voice each frame (chapter 30).

```csharp
var indicator = new SpeakingIndicator(displayName, player);
hud.Add(indicator);

// Each frame after VoiceChat.Frame
indicator.Refresh(client);
```

## Standard settings

A game with `settings.framework` enabled gets the standard groups even without
a declaration file. Run `jage settings list --project Harbour --json` to see
the rows that the project and platform offer. Use the same keys with the
typed handles above. For example, `Settings.Range("audio.volume.music")`
reads the music slider when the project defines a music bus.

A project can select mixer buses and graphics keys in
`assets/settings/settings.json`. This example needs a bus named `music`.

```json
{
  "format": "jage-settings",
  "version": 1,
  "settings": [],
  "buses": ["master", "music"],
  "quality_keys": ["shadows.enabled", "shadows.filter"],
  "standard": {
    "audio.volume.music": { "order": 10, "defaults": { "phone": 75 } },
    "controls.sensitivity": { "default": 1.5 },
    "display.frame_rate": { "hidden": true }
  }
}
```

Include `shadows.level_ends` in `quality_keys` to offer `graphics.shadows.level_ends`.
The row lists `auto` and the distinct placements of the offered tiers, including a saved
choice. A label such as `8 / 25.25 / 60 m` gives the inner radii. Shares use the current
shadow distance (chapter 15, "Shadow levels"). Selecting the tier's default clears the override.

Use `standard` to hide or reorder an existing row. Its `default` or
`defaults` can change the initial value with the same validation as an
edit. The quality resolver owns the defaults of graphics and render scale.
Keep game declarations in `settings`. Each key belongs to one source.

| Group | Keys and effect |
|---|---|
| Audio | `audio.volume.<bus>` takes 0 to 100 in steps of 5. `audio.mute.<bus>` sets the user gain to zero and preserves the slider. The default list takes master, music, effects, ambience, voice, narration and interface where present. Use `buses` for a different list of mixer IDs (chapter 30). |
| Display | `display.mode` and `display.resolution` apply together. `display.vsync` and `display.frame_rate` apply live. `display.render_scale` changes the quality key `render.scale` between 0.5 and 1 in steps of 0.05. A number between two steps, from the project or from the first start's check, shows its nearest step and stays in force until the player moves the row. |
| Graphics | `graphics.tier` offers the project's tiers. The four tiers of the engine have names in the framework's tables (`graphics.tier.<tier>`); a tier of your own shows the term of its name or of `graphics.tier.<name>`, else its name. Each entry in `quality_keys` adds `graphics.<key>` using the registry's states and apply class. A key that takes a name or a number (`render.mip_bias`: `auto` or -2 to 0) offers the name, five even steps of the range and your project's own number. A start or restart choice shows `restart`. The player layer of `graphics.json` stores the tier and key choices (chapter 15). |
| Language | `language.code` offers enabled language codes from the project's localisation sources, with each language in its own name. Selecting one switches the live manager (chapter 12). |
| Controls | `controls.sensitivity` takes 0.1 to 5 in steps of 0.1. `controls.invert_y` reverses vertical look. The game passes look deltas to `controls().look(delta, vertical)` or uses both handles for its own camera. `controls.vibration` enables gamepad rumble from scripts. |
| Accessibility | `accessibility.reduced_motion` toggles the `jage-reduced-motion` class on the active menu root. |

Add `ao.thickness` to `quality_keys` to offer `graphics.ao.thickness`. The choices are
0.08, 0.15 and 0.24 metres at a view depth of 3 m, plus any distinct values from the project,
its tiers and the current selection. The setting affects views with ambient occlusion enabled
(chapter 15, "Ambient occlusion").

### Changing the display

Window mode and resolution belong to the desktop profile. Choose
`windowed` or `fullscreen`, also `maximized` on macOS and Windows and
`exclusive` on Windows. Resolution values are pixel sizes such as
`1600x900`. Windowed and exclusive modes use the selected size. Fullscreen
and maximized modes use the display's size.

The player applies the stored pair to the hidden window before showing its
first frame. At run time, call `Settings.Apply()` once after editing either
or both rows. The confirmation screen focuses Revert and shows the remaining
seconds. Keep calls `Settings.KeepDisplay()`. Back, Revert and 15 seconds of
unscaled frame time restore the previous pair. `Settings.DisplaySeconds`
returns zero outside a trial. Saving or leaving during a trial keeps both
unconfirmed values out of preferences. The prompt uses the project terms
`jage.framework.display.prompt`, `jage.framework.display.keep` and
`jage.framework.display.revert` with English and German defaults.

An offline project edit sets a startup choice. In a running session the same
edit starts a trial. A session JSON result includes `display_seconds`
during the trial. Use `cli.settings` over MCP with these same arguments.

```sh
jage settings set display.mode fullscreen --session editor
jage settings get display.mode --session editor --json
jage settings revert --session editor
jage settings set display.resolution 1600x900 --session editor
jage settings keep --session editor
```

### Frame pacing

Desktop and web games offer VSync values `off`, `on` and `half`.
The frame limit reports `enabled: false` while VSync paces those frames.
The stored cap takes effect again with VSync off. Desktop offers 30, 60,
120 and 144 frames per second and `unlimited`. Web and phones limit the
fixed rates to the reported refresh rate and omit Unlimited. Phones offer
only the cap. A platform with no supported pacing control gets neither row.
Where a display reports a rate, `display` follows that rate, rounded to the
nearest whole number. It checks every second and on regaining focus. A
temporary zero during a monitor change keeps the last rate. Games that
supply their own pacing can hide both rows.

An untouched row leaves the game's pacing alone. A game running at 75 fps
shows the nearest step, 60. Selecting 60 applies and saves exactly 60.
Reset clears the explicit choice and restores 75. Loading a saved numeric
cap between available steps uses the nearest step, rounding ties up.
On a phone or the web a saved Unlimited choice follows the display where
the refresh rate is available.

### Native integration

Include `jage/framework/standard_settings.hpp`. Pass a `StandardSettings`
object to `Settings::install` and keep it alive as long as the registry.
`StandardOptions` connects the window, mixer, language manager and quality
surface. The player supplies these and drives `Settings::frame` on the
services clock. Use `settings()->standard()` in the enabled game.
`framework.standard` covers the native effects, frame pacing, confirmation
and graphics file. `framework.standard_game` exercises project commands,
game startup and the managed menu.

## Game framework privacy and support

The optional `engine/framework` target `jage_framework` provides `jage::framework`
in `jage/framework/privacy.hpp`. Set `framework` to `true` under `settings` in
`project.json` to select that player and the `Jage.Framework` assembly (chapter 28).
A game can use the log helper without configuring telemetry. Fatal errors and
the previous session notice belong to the player in every project (chapter 26).

### Ask for permission

Add the following object as `settings.telemetry`. Replace the sample receiver with
your own EU service. `selfHostedEu` is the operator's declaration. Use HTTPS
except on loopback. `apiKey` is a public ingest key distributed with the game.

```json
{
  "endpoint": "https://reports.example.invalid/batch",
  "selfHostedEu": true,
  "apiKey": "public-ingest",
  "controller": "Example Games, 1 Example Street, Berlin, Germany",
  "privacyContact": "privacy@example.invalid",
  "privacyVersion": 1,
  "retentionDays": 90,
  "captureErrors": false,
  "flushIntervalSeconds": 30
}
```

Give the publisher's name and address in `controller` and a contact address
in `privacyContact`. Both fields are required for every publisher. An absent
or blank value disables telemetry and leaves local support available. Raise
`privacyVersion` when the notice or purpose changes. Describe game events in
`eventsEn` and `eventsDe` before calling `Privacy.Track("level.opened", "tutorial")`.
Use developer-defined values only. Keep account identifiers and player text out
of event names, properties, settings keys and diagnostic messages.

The generated client start system opens a modal document above the game's
start menu. It offers Crash reports and Usage data together,
either alone or neither. Privacy opens two pages with a way back. Each page
ignores submit for half a second. With no valid receiver or a current answer
the game skips this step. To place it yourself, call `Privacy.AppendBoot(steps)`
in `IGame.Setup` after registering the language step. The list takes
`Func<Element, bool, Action, ConsentStep?>`. Pass a parent, the German language
flag and the advance action. Call `Update(seconds)` on the active step each
frame. `Privacy.Boot` creates the same step directly.

Append `Privacy.Settings(parent, german, saves, settings)` to General. The last
two arguments are optional. The returned `PrivacyRows` exposes two independent
toggles when configured. Changes take effect immediately. `Reset()` withdraws
both permissions and leaves an unanswered question open. A revoked category
loses its buffered lines and queued items. A request already in flight can
reach the receiver.

### What the receiver gets

The service records an answer, UTC time and configuration digest in the private
`jage-privacy/consent.json` of the game. A different configuration invalidates
the answer and queue. A profile that cannot save asks again on the next run.
The two categories start off. Crash permission covers script faults, fatal
exits, interrupted sessions and, with `captureErrors`, error diagnostics.
Reports group repeated messages and retain up to 30 scrubbed log lines. The
limits are five reports per minute, 30 per session and three per fingerprint.

The report of an interrupted session takes its lines from the log of that run.
When crash reports are allowed, and at each start with that permission, the
service writes a line with a random mark into the log. Only lines behind the
mark go into the report, so nothing from before the choice does. A log without
the mark gives a report without log lines.

Usage permission covers session start and duration and the game's own events.
Call `Privacy.SettingsSaved(json)` when loading and saving non-personal settings.
The first snapshot supplies the enabled accessibility options. The service
counts changes by setting name. `Privacy.Count("hints")` increments a custom
counter. Withdrawal clears snapshots and counters along with queued events.

### Typed telemetry events

Instead of hand-built strings, declare versioned telemetry events in the schema (`JAGE_TELEMETRY_EVENT` in C++, `[TelemetryEvent]` in C#, chapter 03). The schema generator produces the C++ and C# recording surfaces (`jage::framework::record_telemetry`, `Jage.Components.TelemetryEvents`, generated `Record()` methods on `[TelemetryEvent]` structs, and `Privacy.Record`), the type reference (`docs/api/events.md`), and JSON inspector metadata:

```sh
jage telemetry list [--json]
jage telemetry inspector [<event>] [--out <file>]
jage telemetry docs [--out <file>]
jage telemetry generate --cpp|--csharp [--out <file>]
jage telemetry validate <event> (--payload <json> | --payload-file <path>) [--json]
```

Every typed event is validated against its declared schema before queuing (rejecting out-of-range values, non-finite floats, invalid enum entries, unsupported `$v`, and undeclared fields), serialises `FixedString` fields as UTF-8 text before personal-identifier scrubbing, emits its payload once under `data` (never duplicated in `properties`), appends to the in-memory queue without blocking the caller's thread on disk sync, warns once like `Privacy.Track` when `eventsEn`, `eventsDe`, or `privacyVersion` does not cover custom events, and is gated by its declared consent category (`Usage` requires usage consent; `Crash` requires crash-report consent). In C#, `SchemaGenerator` emits `JAGE0015` when a `[TelemetryEvent]` declares a `Jage.Buffer<T>` field (use `FixedList<T, TStorage>` or an `[InlineArray]` field instead). Withdrawing a category purges queued typed events of that category alongside counts and crash reports. The framework registers `SessionTelemetry` (version 1, `Usage`) and records it automatically at clean session shutdown when usage consent is active. `schema.telemetry`, `framework.telemetry`, `framework.privacy`, `scripting.types`, and `scripting.telemetry_fields` pin round trips, migrations, fixed-string scrubbing, session summary recording, invalid and undeclared field rejections, stable generated output, and category consent enforcement.

The worker posts schema 1 JSON with `crashes` and `events` arrays, game and
platform information, consent version, time and categories under profiler zone
`framework.privacy.send`. It sends `X-SF-Telemetry-Schema: 1` and uses the
configured bearer key. The queue holds up to 100 items and 64 KiB, preferring
reports, with an explicit seven-day
age bound (`kPrivacyQueueMaxAgeSeconds`, `Privacy.DefaultQueueMaxAgeSeconds`,
clamped to `retentionDays` when shorter and queried via `Privacy.QueueMaxAgeSeconds`).
Append, save, restore and delivery prune expired usage events and crash reports
before persisting or posting, so expired items are never evicted ahead of valid
newer records and never leave the device during offline restarts or retries.
The same check drops items with a missing or malformed time and items more than
300 seconds ahead of the clock, and restore rewrites `consent.json` when it
removed any. A system clock set back by more than five minutes during a session
therefore drops the items recorded before the change.

A request takes at most 20 items. After a reply the game saves the shorter queue
to `consent.json` at once and, when the receiver took the batch, sends the next
one until the queue is empty. Network failures, 408, 429 and server errors back
off up to one hour. `Privacy.Flush()` wakes the worker; five seconds after a lost
connection or acknowledgement it tries again (a flush before that waits for the
rest of them), and after 429 or a server error it keeps the waiting time, so a
game that flushes every frame presses neither a dead line nor a busy server.
`Privacy.Sending` covers both a pending flush and its request. A repeated
item keeps its 32-digit ID.

No event arrives twice at a receiver that checks the ID: a crash between the
acknowledgement and the save sends that batch again. No event is missing after an
orderly end and within the bounds of the queue; a crash loses what was recorded
since the last save, at most a minute and one `flushIntervalSeconds`. The receiver
should also honour the displayed retention period and discard network addresses.
At quit the game saves unsent records for the next run.

### Help a player share a log

On desktop the support actions show `PlayerLog.Path`, copy the path, reveal
the file and write a local ZIP. `PlayerLog.PreviousPath` names the rotated log.
`PlayerLog.CreateBundleAsync` returns the saved path or an empty string on
failure. The writer tries Desktop, Documents, home and the log folder in order.
Repeated exports in one second have different names. The player reviews the
archive and chooses whether to share it. The game sends nothing from this action.

The ZIP contains system and build information and up to the last 8 MiB of each
available log, starting on a line boundary. Optional settings come from a
callback returning a JSON object of non-personal numbers and booleans. A
`Saves` instance adds a count and metadata for the ten most recent occupied
slots. Titles and details appear as lengths. Payloads and thumbnails stay out.
The newest crash report beside the log goes in unchanged as
`crash-report.txt`, since it holds no names, paths or lines of the game
(chapter 04, "Crash reports"); `support-info.json` has its file name as
`crashReport` next to the build.
The `framework.support` profiler zone covers the ZIP writer.

Log lines pass the scrubber of the player's reports (chapter 26, `jage report
scrub`), one token at a time. The bundle alone hands it the versions the
engine knows (`telemetry::KnownVersions`): `core::version_string()`, the number
part of `platform::os_version()` and the game's `settings.player.version`. A
token that is one of them stays, without regard to case, a `v` before it and
brackets or punctuation around it. The project writes the third one, so it
counts only in the form of a version: three numbers, alone or with a tag that
starts with a letter (`-dev`, `-rc.1`, `+abc`). A project version such as
`10.1.2.3` or a mail address opens nothing in the log. A known version does not
lift the rules before it: a token with `/`, `\`, `@`, `=`, `%` or the login
name and a value behind an account or credential name are blackened. Every other
token is judged as in a report, so a date or a short address stays hidden.
`jage support` runs without the game and knows the engine and the system alone.

In `support-info.json` the engine writes `gameVersion` (at most 64 bytes), `os`
(the system's own answer) and `frameworkVersion` as they are, whatever their
form; no player or script text goes into these three. Crash reports and event
batches carry the same `gameVersion`, and their text passes the scrubber
without any known version. `player.reports` and `framework.privacy` pin it.

For a log already on disk, use the CLI or MCP `cli.support` with an existing
output directory. The command returns a JSON object with the saved path.

```sh
jage support --log logs/player.log --out exports
```

Inspect the telemetry event schema, persisted consent state and offline delivery
queue without exposing raw player payloads or credentials through `jage telemetry`
and its registered MCP twin `cli.telemetry` (`jage/framework/telemetry_inspect.hpp`,
profiler zone `framework.telemetry.inspect`):

```sh
jage telemetry schema [--project <dir>] [--schema <file>] [--event <name>] [--json]
jage telemetry consent [--project <dir>] [--data <dir>] [--json]
jage telemetry queue [--project <dir>] [--data <dir>] [--json]
jage telemetry scrub [--text <text>] [--file <path>] [--stdin] [--json]
jage telemetry check --endpoint <url> [--json]
```

`schema` combines the built-in framework events, declared schema telemetry events
(`is_telemetry`, never gameplay events), and an optional project file
`telemetry.schema.json` (or `--schema <file>`, without adding keys to
`settings.telemetry` or changing the consent policy hash), rejecting malformed JSON,
unsupported versions, duplicate names, invalid categories, invalid field types or
bounds and PII/credential field names (`email`, `password`, `token`, `apiKey`,
`secret`, `ip`, `username`, etc.). `consent` reports policy match, configuration
validity and consent flags while omitting `apiKey`, contact strings and credentialed
URLs. `queue` reports item counts, byte budget usage, expiry by the age bound above, consent
match, duplicate IDs and safe metadata-only entries (8-char ID prefix, scrubbed
field key names, crash fingerprint and line counts; never property or data values,
log lines, stack traces or messages) alongside pending `jage-reports` counts.
`scrub` reads from `--file <path>` (scrubbed line-by-line up to 256 KiB) or `--stdin` (CLI only, refused over MCP so protocol stdin never blocks), or `--text <text>`. `consent` and `queue` resolve the game's product data folder from `--project` or take `--data <dir>`, and fail if neither is passed. `validate` takes inline JSON via `--payload` or a confined file via `--payload-file <path>` (use `--payload-file` over MCP). `jage telemetry` does not load game assemblies, so C# `[TelemetryEvent]` types are inspected from `telemetry.schema.json` or `--schema`.

`framework.privacy` exercises the managed game, a loopback receiver, offline
restart expiry, lost acknowledgements over a restart and over the 20-item batch
boundary, ZIP contents and offscreen fatal dialogs. `framework.privacy_queue`
pins boundary timestamps, `retentionDays` clamping, save pruning, stale offline
restore, expiry during retry backoff and in-flight failures, valid newer records
and consent withdrawal on a private store with its own clocks and receiver.
`framework.privacy_delivery` pins the time format and the edge of the bound,
the save after each reply and what a flush does after a lost connection and
after a refusal, and that a flush is kept until its five seconds are over
however short `flushIntervalSeconds` is.
`framework.telemetry_cli` verifies schema
validation diagnostics, safe consent and queue inspection without payload or
credential leakage, byte-identical CLI and MCP `cli.telemetry` parity across all
telemetry subcommands, and MCP project path confinement. The `framework/privacy`
scene probe checks endpoint policy, redaction, fingerprint grouping, the age
bound of the queue and logging during a write; `framework/telemetry-cli` checks
schema inspection and redaction; and `framework/bundle-metadata` checks that only
integer `savedUtc` values enter the newest-first slot list.

## Input hints

Each open framework screen has a bottom row named `jage-hints`. Leave 48 pixels
free at the bottom of the layout. Enter and Escape identify Confirm and Back. Both captions are the terms
`jage.confirm` and `jage.back` in the language of the screen from its first
frame, also on the settings screen, the boot screens, dialogs and save pages.
A gamepad press selects the south and east glyphs on the next UI update.
Touch uses tappable captions. A click or tap sends Submit to the focused control
or Cancel through the screen's normal back handler. The hints stay out of the
keyboard and gamepad focus order. Settings and save screens reserve a row
for the hints so they never cover the footer. The reader skips the two
standard prompts, which repeat Submit and Cancel, and reads custom hints.

Add a prompt for an action in a screen's `OnCreate`. Supply the same handler
that the game's action invokes for a pointer or a finger.

```csharp
AddHint(inspect, "Inspect", Inspect);
```

The returned `InputPrompt` tracks changes to the action's bindings. Its name
is `jage-Map-Action-hint` for alphanumeric names. The two standard prompts are `jage-confirm` and
`jage-back`. Use the `jage-hint` class to style the prompts. In C++ include
`jage/framework/hints.hpp` and call `jage::framework::add_hint` with the open
document, a name, caption and three glyph names in a `Hint`, and an optional
activation callback. Chapter 13 lists the glyph sets.

## Controls and remapping

After creating the game's action maps in setup, call `Menus.LoadBindings()`
to restore the player's overrides before the first gameplay input. It uses
`controls.json` under `Application.PersistentDataPath`. Supply a file path for
a different player profile. Check the return value. An unreadable or invalid
file reports a warning. A missing file starts with the game's bindings.

On your own controls page, call `Menus.BindingGlyph(binding, deviceClass)`
for the selected binding. For one side of an axis, pass `BindingPart.Negative`
or `BindingPart.Positive` as the third argument. `Menus.ControlName(path)`
gives the display text for a control. Call `Menus.SaveBindings()` after a
change. It returns false if no profile was loaded or the write failed.

Open the built-in page from a button with
`Button("controls").Clicked += () => Menus.OpenControls();`. The page loads
the default file on first open if setup has not selected a profile.
`Menus.Current` returns the top managed screen. It is null for a native screen
or an empty stack.

The page groups every registered action by map, including disabled maps.
It shows the first keyboard or mouse binding and the first gamepad binding.
An action with no bindings still has a row. A composite has a summary and
separate negative and positive controls. Select a cell to listen for that
column's device. The setting `controls.listen_time` limits the listening
(unlimited unless the player chose 5, 10 or 30 seconds). Escape, gamepad
Start or the Cancel caption ends the capture. A reserved control (the guide
button, the system keys, print screen) is refused with a message and the
listening goes on. A conflict starts on Cancel. Swap exchanges compatible
bindings and Replace clears the previous assignment. Swap is not offered when
the control that goes back would meet a third action (chapter 22, "Scopes").
Reset restores one action and Restore defaults resets the maps.

Every word of the page is a term. The framework's own words are the terms
`jage.controls.*` of its tables (`engine/framework/assets/loc`, English and
German). The names of a game's maps and actions come from the game's terms:

| Term the game writes | Shown as | Without the term |
|---|---|---|
| `input.<map>` | the heading of the map | the map's name |
| `input.<map>.<action>` | the row of the action | the action's name |
| `input.<map>.<action>.negative`, `.positive` | the two sides of an axis | the action's name with ` -` and ` +` |
| `input.<map>.scope.<scope>` | in brackets behind the action | nothing |

`Menus.MapName`, `Menus.ActionName` and `Menus.ScopeName` return the same
texts for a screen of your own. A project with localisation that lacks one of
the first, second or fourth kind for an input asset under `assets/` finds it
under "Missing terms referenced in project" in the Localisation panel and in
`loc.validate` (chapter 12). The page follows a change of language, of the
keyboard layout and of the active device while it is open.

Each accepted change writes the input override JSON from chapter 22 through
a temporary file beside the selected file, which keeps the entries of maps that
are not registered at that time. The status line reports a failed
write. Closing or covering the page cancels an active capture. The built-in
`jage/controls.xml` and `jage/menus.uss` ship in the optional library.
The project needs no copy of either asset.

### Binding rows

A settings row of type `binding` names a map, an action, a slot and a device
(above, "Game settings"). On the built-in settings screen of a C# game the row
is a button. It shows the key as the current keyboard layout labels it, or the
glyph of the gamepad in use. Activating it listens for the next control of the
row's device with the rules of the controls page: Escape or gamepad Start
cancels, reserved controls are refused, `controls.listen_time` limits the wait,
and a control another action holds opens a dialog with Cancel, Swap and
Replace. The action must be registered (`InputActionMap.Find` by the row's
map); a row without one says that it cannot be changed here.

The hint line below the rows carries the messages. A message stays until the
player moves to another row, then the line shows that row's hint again.

The row's `apply` decides when the action keeps the control:

| `apply` | The action has the new control |
|---|---|
| `live` | at once |
| `confirm` | when the player applies the edit; leaving without it puts the old control back |
| `restart` | from the next start |

At every start a control the player chose goes back on its action. The game
needs no `onApply` for it. This happens when the game registers the action map,
also for a map that a later scene makes. A row at its default changes nothing at
the start, so give the row and the map the same default.

While the settings screen is open the actions have what the rows show, so a
second row finds the control of the first one taken. The game's own maps stand
still during that time.

Swap with another binding row exchanges both settings and is offered when both
rows have the same `apply`. A live row can also swap with an action that has no
row, or take its control with Replace. Both change the action map. Replace is
not offered for the control of another row, because a binding setting cannot be
empty.

When the game called `Menus.LoadBindings`, its file gets every control a row
keeps, an unconfirmed edit left out. An action without a row has its change in
that file alone, so without the call it is back at its default after a new
start. At the start a control the player chose in a row wins over the one in
the file. Rows that change in the same frame, as with Restore defaults, are one
write at the end of that frame. The file keeps the entries of maps that are not
registered while it is written, and `Menus.LoadBindings` does not warn about them.
`BindingSetting.MapName`, `ActionName`, `Device` and `Slot` give a game the
row's declaration.

Give an action either a binding row or its place on the controls page. The
controls page does not change the setting of a row.

## Achievements and stats

Use `Achievements` for the framework catalog and the progress it stores. `Jage.Store.Unlock`, `Jage.Store.SetStat` and `Jage.Store.AddStat` call the active store provider directly (chapter 04). A framework backend can use that provider. Call only one path for each change so an increment reaches the store once.

Enable the framework in the project as above. Put the catalog in
`assets/achievements.json`. Both player APIs, the CLI and its MCP twin use
the same validator. A game can also pass the JSON directly at initialization.

```json
{
  "stats": [
    {"id":"fish","type":"int","min":0,"incrementOnly":true,"maxChange":4,"steam":"FISH"},
    {"id":"speed","type":"float","min":0}
  ],
  "achievements": [
    {"id":"cast","title":"awards.cast","hidden":true,"steam":"CAST"},
    {"id":"catch","target":10,"stat":"fish","notifySteps":5},
    {"id":"ports","target":3,"googlePlay":"gp_ports","gameCenter":"com.example.ports"}
  ]
}
```

```sh
jage achievements validate --project Harbour
jage achievements list --project Harbour
```

Each id is unique across both arrays. A missing platform name uses the game
id. Platform names must be distinct within a backend. The validator rejects
unknown stat types, an invalid range, a default outside the range, duplicate
names and a progress stat that is missing or has the wrong type. A positive
`target` enables progress. A bound achievement takes its progress from its
integer `stat`. Once unlocked, it stays at the target. For an independent
counter use absolute or additive progress. Progress stops at the target.
Negative additions and reports that would reduce progress return false.
An ordinary achievement needs only an id. `hidden` describes its store entry.

Import `Jage.Framework` and initialize the service in `IGame.Setup(GameSetup game)`.

```csharp
if (!Achievements.Initialize(game)) return;
Achievements.Unlocked += id => Log.Info("game", id);
Achievements.IncrementStat("fish", 1);
Achievements.SetStat("speed", 3.25f);
Achievements.AddProgress("ports", 1);
Achievements.ReportProgress("ports", 2);
Achievements.Unlock("cast");
Achievements.Store();
```

The stat overload must match the type. Both types use 32 bits and start at
`default` or zero. Values clamp to `min` and `max`, which default to the type
limits. `incrementOnly` refuses reductions and `maxChange` limits the absolute
change per call (zero disables the limit). Invalid calls, nonfinite values
and unchanged values return false. Inspect `Get(id)` for value, target,
unlock time in Unix seconds, pending and local-only flags. `Snapshot()`
includes all entries, queued operations with their times and the last sync
result. A snapshot allocates. Use `StatChanged`, `ProgressChanged`, `Unlocked`,
`UserChanged` and `Synced` to update a view. Local changes take effect
immediately. A remote load does not announce a new unlock.

### Sign-in, offline play and stores

The default `LocalAchievements` binds `local`. To follow a different primary
account, pass `new LocalAchievements(() => playerId)` as the second argument.
A null or empty id means signed out. The game owns platform sign-in. The
framework polls the provider each frame, loads the current user, merges
progress by maximum and reapplies pending changes over the loaded state.
`SyncState` is NoUser, Offline, Syncing, Pending or Synced. `Sync()` requests
a fresh load. `Store()` requests a checkpoint. Observe `Synced` for the
result, including failures, corrections and rejection counts.

Chapter 33's durable key-value store lives at
`<PersistentDataPath>/achievements/<backend>`. Each account has a `user.<id>`
record. Changes made while signed out accumulate in `unbound`. Binding
saves the new record and removes `unbound` in one atomic batch. Changes to
the same entry coalesce, except for an operation in flight. A completion
carries the token of the request, so a response for a previous user cannot
change the current one. Unknown catalog entries survive rewrites. Obsolete
operations are discarded with a warning. A missing or rejected platform
name stays local until a load finds it configured. The queue retries after
5 seconds, doubling to 120 seconds. Signing in resets the delay.
Dirty records save every 30 seconds, on the frame after an unlock, at a
checkpoint, on a user change, focus loss, menu pause, suspend and shutdown.

### Platform adapters

Supply one backend in `Initialize`. The client owns the SDK and its sign-in
flow. The three interfaces below take platform names, never game ids when
a mapping exists. Calls begin on the game thread. The mobile callbacks
may complete on another thread. Only the game thread applies their results.

| Backend | Game or module supplies | Behaviour |
|---|---|---|
| `new Jage.Steam.SteamAchievementAdapter(gateway, appId).Backend` | The jage-steam package and its `ISteamStatsGateway` client extension of `ISteamGateway` | Read published achievements, times and typed stats. Send absolute values in steps bounded by `maxChange` relative to the last successful store. |
| `GooglePlayAchievements(games)` | `IPlayGamesAchievements` with the signed-in player id, a load, unlock and SetStepsAtLeast | Configure incremental achievements with exactly `target` steps. Load current steps. A completed standard entry needs a positive unlock time. Resend an accepted unlock reported locked once. |
| `GameCenterAchievements(games, banner: true)` | `IGameCenterAchievements` with authenticated game player id, descriptions, reported percentages and report completion | Merge reported progress into configured descriptions. Send increasing whole percentages, rounded down, and 100 at unlock. A target of three maps to 33, 66 and 100. |

On mobile, stats stay in the player's store and a bound achievement sends
progress. For Steam, bind the same progress stat and target in the store.
`notifySteps` divides the target into equal intervals for progress popups.
Steam owns its cache of accepted unlocks and stats. The framework tracks
progress, local-only entries and unaccepted work. The module supplies
`StatsReceived` for the current app and account, and `TryStored` in callback
order for both progress indications and stores. An indication cannot
complete a store. A store is due every 60 seconds with changes, immediately
after an unlock or at a checkpoint. A missing reply times out after 30
seconds. A correction reloads and retries the desired stat from the new
baseline once. A second correction keeps the server value. The adapter
implements `ISteamUserStats` and constructs `SteamAchievements`. Its
callback pump leaves authentication replies in the gateway for admission.
Keep the SDK bindings and account sign-in in the client package.

### Native service and presentation

Include `jage/framework/achievements.hpp`. The optional player exposes
`jage::framework::start_achievements(json, backend, user)` (empty JSON loads
the project file) and `jage::framework::achievements()`. For a standalone
service, parse with `read_catalog`, construct `Achievements` with a borrowed
`jage::persist::KvStore` pinned to the storage user, then call `bind`.
Call `update` with unscaled seconds, `next` to fetch a platform request and
`finish` with its token, outcome and the snapshot for a load. An absent
snapshot name means unknown. The local backend needs no platform calls.
The player drives updates and owns its store. `JAGE_ABI_ACHIEVEMENTS`
appends `achievement_command` to the generated ABI (chapter 22). The
profiler zone is `framework.achievements`.

`Achievements.ShowDebug(true)` opens the development overlay. It shows
backend, account, sync state, every entry and up to 20 queued operations.
The overlay refreshes on events and twice per second. Turn it off with
`ShowDebug(false)`. Unlocks show for three seconds each on sorting order
2000, above the menu stack. The notice uses the term
`jage.framework.achievement.unlocked` with English and German defaults
and the entry's `title` term with the id as fallback. Both documents pass
pointer and keyboard input to the game. A release player refuses the overlay.

A game that announces unlocks itself switches the box off with
`Achievements.ShowUnlocked = false` (C++: `achievements()->show_unlocked(false)`)
or, without code, in `project.json`:

```json
{"settings": {"framework": true, "achievements": {"showUnlocked": false}}}
```

It is on by default. With the box off no document is made and nothing is
queued, so switching it on again shows only later unlocks. `Unlocked` fires
either way and the development overlay is not affected. The project setting
is read when the service starts. A value set from code, before or after
`Initialize`, replaces it until `Close`.

An entry without a `title` shows its id in the box. `jage achievements
validate` names every such achievement.
`framework.achievements`, `framework.achievement_sync` and
`framework.achievement_game` exercise the service, platform adapters with
scripted replies, and a game across two launches.

## Platform accounts and store

Enable the framework in the project as above. In setup, choose the platform
services before loading progress. A desktop game starts with the single user
`local`, no owned content and the built-in error dialog. A game with its
own licence check can supply a catalog and replace its owned set.

```csharp
using Jage.Framework;

PlatformServices.SetCatalog([
    new Entitlement("maps", "https://example.org/maps"),
    new Entitlement("music", "https://example.org/music")
], "https://example.org/game");
PlatformServices.SetOwned(["maps"]);
if (PlatformServices.IsOwned("maps")) EnableMaps();
```

Read `PlatformServices.Users` in primary-first order. `PrimaryUser` is null
when signed out. `RequestUser` and `SignOut` return a `PlatformResult`.
Use `HasUserPicker`, `CanSignOut` and `IsSignedIn(id)` to decide which
account actions to offer. The desktop has no picker or sign-out. Subscribe to `SignedOut`, `SignedIn`
and `PrimaryChanged` to replace the user's handles on a switch. The outgoing
account is already absent during its event. Treat `Cancelled` as a dismissed
request. The native API in `jage/framework/platform_services.hpp` accepts
an `AccountProvider` for platform pickers and multiple users, and an
`EntitlementProvider` for ownership checks and store pages. The bound game
gets its instances from `platform_services()` and `platform_storage()` in
`jage/framework/runtime.hpp`.

For a Steam game, set `player.steam_app_id`, add the jage-steam module and
call it first in `Setup`:

```csharp
public void Setup(GameSetup game)
{
    Jage.Steam.SteamGame.Start(game);  // account, DLC, saves, keyboard, achievements and the overlay's pause
}
```

Without Steam it returns false and the game goes on with the machine's own
saves. A game that wires the parts itself opens `SteamClient` and passes it to
`PlatformServices.UseSteam` as the `ISteamPlatformGateway`. The module owns
initialization, callback pumping and shutdown. It reports a decimal account
id, persona name, numeric handle and game app id. Supply each DLC's app id
with `new Entitlement("maps", AppId: 12345)`. The framework requests the
installed check by default. Set `RequireInstalled` to false for a related
app that needs only the subscription check. The account poll runs every
second and the content poll every five seconds. Call `Refresh()` after an
install notification. `EntitlementsChanged` fires on a changed owned set.
Use this client result to show installed content. Grant purchased items only
after server validation. `OpenStore("maps")` opens that app's overlay page
or its Steam web page when the overlay is unavailable. Omit the id for the
game. The desktop uses HTTPS links supplied by the catalog.

### Handheld native text input (Steam on-screen keyboard)

In a handheld session (Steam Deck or Steam Big Picture), focusing a `TextField`
or `NumberField` inside a framework `MenuStack` requests the native Steam
on-screen keyboard through the optional provider seam rather than opening the
general software keyboard or the lobby overlay. Native hosts attach the provider
via `SteamGateway::text_input` (passed to `PlatformServices::steam`) or
`PlatformServices::text_input`, and bind `MenuStack::bind(PlatformServices*)`.
Managed games override `IsHandheldSession`, `ShowTextInput`, `PollTextInput` and
`DismissTextInput` on `ISteamPlatformGateway` or install a standalone
`ITextInputProvider` with `PlatformServices.UseTextInput`. Calling
`MenuStack::request_text_input` or `Menus.RequestTextInput` also triggers the
provider on demand for the currently focused text field.

The request carries the field's box, so a field focused in the step that shows
or adds it waits for the style and layout pass of the next `MenuStack::update`
and asks then: in the player and the editor in the same frame for code in
`Update`, a simulation step or a UI handler. A field that is hidden again or left
before that pass, or whose screen changes in it, asks for nothing; the answer of
an explicit request in that step says only whether a provider is there. The
fallback waits in the same way.

The request carries the field's placeholder or label as description, its initial
text, single-line or multi-line mode, `max-length` cap and world bounding box in
panel layout units (multiplied by `Document::pixel_grid()` when set; hosts with
an external panel scale convert to window pixels before forwarding). Protected
password fields (`password="true"` or a labelled password wrapper) request
`TextInputMode::Password` with an empty initial value, keep `display_text()`
masked and never emit entered text to diagnostics. On submission
`Document::submit_text_entry` applies the entry through the same path as typing
and confirm: `TextField` updates text, `bind="..."` data sources,
`on_text_changed`, `change` and `confirm`; `NumberField` validates against
`low`, `high` and `decimal-places`, closes its software number pad so leaving
focus preserves the submitted number, updates its binding and plays
`Cue::Error` on refused input. Tree-survival checks stop dispatch if a handler
removes the field. On cancellation `Document::cancel_text_entry` preserves the
existing value and closes any open number pad, no `change` or `confirm` runs,
`Cue::Back` plays, and focus returns to the field without popping the screen or
re-opening in a loop; pressing gamepad A (Enter from a gamepad or navigation Submit), tapping the
focused `TextField` or `NumberField` or calling `Menus.RequestTextInput`
re-opens the keyboard, while a physical keyboard Enter still confirms
single-line fields, without opening it, and inserts newlines in multi-line fields.
Leaving or covering a
screen, focusing another element, or removing, hiding or disabling the field
calls `dismiss` on the provider so the keyboard never outlives its field.
`PlatformServices.UseTextInput(null)` clears a standalone override without
detaching an installed `ISteamPlatformGateway` keyboard, and detaching the
runtime dismisses any active keyboard before clearing the gateway. When no
provider is installed or `show` returns false, focus stays on the text field so
direct keyboard typing continues and `MenuStack::on_text_input_fallback`
(`Menus.TextInputFallback` in C#) fires when a request cannot open.

Tests: `framework.platform_services`
(`steam_text_input_submit_cancel_protected_and_unavailable_fallback`),
`framework.menu_stack`
(`handheld_text_field_requests_steam_keyboard_and_handles_submit_cancel_focus_password_and_fallback`,
`handheld_keyboard_covers_number_field_bindings_reopen_field_lifetime_and_removal`,
`the_handheld_keyboard_opens_for_a_field_focused_in_the_step_that_shows_its_box`),
`framework.platform_game`, the `steam-keyboard` test-scene probe and
`jage steam keyboard submit|cancel|password|fallback`.

Device check on Steam Deck or Steam Big Picture with `jage-steam`:
1. Start the game in Gaming Mode (or Big Picture with a gamepad) with the Steam
   gateway wired to `ISteamUtils::IsSteamRunningOnSteamDeck` /
   `IsSteamInBigPictureMode` and `ISteamUtils::ShowGamepadTextInput`, reading
   the submitted string with `GetEnteredGamepadTextInput` on
   `GamepadTextInputDismissed_t` (`ShowFloatingGamepadTextInput` injects OS
   keystrokes directly into the focused field instead of returning text through
   `GetEnteredGamepadTextInput`, so `TextInputProvider` wires
   `ShowGamepadTextInput`).
2. Focus a single-line text field and a `NumberField`, confirm an entry in each,
   move focus away and verify both values and their bound data stay updated
   without re-opening the keyboard in a loop.
3. Focus a second text field, cancel with B and verify the prior value stays
   untouched, the screen stays open and focus remains on the field; press A,
   tap the field or call `Menus.RequestTextInput` to re-open the keyboard.
4. Focus a `password="true"` field and verify the keyboard opens in password
   mode with no pre-filled secret, the field remains masked on screen and logs
   contain no plaintext.
5. In a handheld session with the Steam overlay disabled, verify focusing the
   field keeps focus active, fires `Menus.TextInputFallback` and accepts direct
   keyboard input; outside Steam (non-handheld desktop), verify focusing does
   not open the Steam keyboard or fire `TextInputFallback` while direct typing
   works and an explicit `Menus.RequestTextInput()` returns `NotSupported` and
   fires `Menus.TextInputFallback`.

`PlatformServices.ShowError(ErrorKind.Storage, detail: "Slot 2", code: 12)`
queues a modal with a localized title and explanation, the detail and the
error code. Supply title and message to override the English and German
defaults. The modal requests pause, focuses OK and handles Back like OK.
`ErrorDismissed` fires as it closes. Native hosts can install their own
`PlatformMessages::display` and call `dismiss()` on completion. Without a
display the framework logs through the engine diagnostics.

## Platform storage

Read `PlatformStorage.Current` after selecting the services. The returned
handle remembers the backend and user. Reacquire it on a user change.
An invalidated handle returns `SignedOut`. `PlatformStorage.Users` lists
the primary handle first and includes the local one when available.
`Capabilities` reports cloud use, remote reads, a separate persistence
step and the container limit. Check names with `PlatformStorage.IsValidName`.
The save folder may be reached through a link, such as an `AppData` moved to
another drive: the first transaction takes the folder's own name, and every
save goes below it.
An account key is `p-` and the
lowercase hex of its UTF-8 bytes, or `h-` and a truncated SHA-256 digest
when that would exceed 64 characters. Use `storage_user` and
`decode_storage_user` in native code. Only the short form is reversible.

| Backend | Setup and durability |
|---|---|
| Desktop | The local user owns `jage-storage/local` under the game's persistent data directory. Each container is an atomically replaced `.jage` file. |
| Steam Cloud | The module's Remote Storage gateway replaces one archive per container under `jage/` in the active user's app storage. It reports quota through `Space`. Sign-out disables access. The game never enumerates another prefix. When Steam replaces a file the running game wrote, both versions stay and `Resolve` decides. |
| Web | The page restores persistent files on launch. A commit flushes the origin private file system. `NotPersisted` means reads already see the change. Retry `Persist()` and check `Budget.HasUnpersistedChanges`. |
| Apple | `UseICloud()` opens the entitled ubiquity container in the background. Its `jage-storage` directory holds coordinated documents. The local user remains available. Reacquire `Current` when the iCloud identity becomes available. A download can return `Busy`. |
| Android | Local files use the app's internal storage and [Auto Backup](28-build.md#android). Pass an `IPlayGamesGateway` to `UsePlayGames` to select the authenticated player's saved games. The client handles sign-in and opens snapshots with manual conflict resolution. A signed-out player has local storage. |

The Play Games archive is named `jage_<container>`. The complete archive
must fit in 3,000,000 bytes, with 8 KiB reserved for overhead. The cover
image may occupy up to 800,000 bytes. When only backups put the archive
over its limit, the framework drops those backups and logs a warning.
A cloud gateway gets the archive, the metadata fields (including `title`
and `detail`) and icon, and a flag for conflict resolution. It must keep
the previous version if publication fails. `State` reports local, syncing,
synced, offline or conflict. `List(out var names, conflictsOnly: true)`
finds unresolved conflicts. Read the other version with
`StorageVersion.Remote`, then use `Resolve` with Local or Remote, or
`Commit` with `merge: true` to replace both sides with one exact result.

Call `storage.Sync(out var state)` when the game resumes or refreshes the
save list. It compares committed timestamps with the previous scan and
local commits. Subscribe to `ExternalChange` and `ConflictDetected` on
that handle. The first scan establishes the baseline and reports existing
conflicts. An unresolved conflict emits once until resolved. A scan can
read each container, so keep it outside the frame loop.

Container and blob names are 1 to 64 lowercase ASCII letters, digits,
periods, hyphens or underscores. Start with a letter or digit, omit a final
period and avoid reserved device names. A container carries a timestamp,
metadata and named byte arrays with a previous version per overwritten blob.
The versioned directory, each current blob and each backup have independent
checksums. If a current blob is damaged, read its backup and replace the
blob. The repair keeps the last good copy. The native
`StorageTransaction` stages updates until `commit()`. Destruction or
`cancel()` discards them. Reads see the committed version and a second
writer receives `Busy`. The managed equivalent submits a batch in one call.

```csharp
var storage = PlatformStorage.Current;
var changes = new Dictionary<string, byte[]?> {
    ["world"] = worldBytes, ["player"] = playerBytes, ["old"] = null
};
var meta = new StorageMetadata(new Dictionary<string, string> {
    ["title"] = "At sea"
}, thumbnail);
var result = storage.Commit("slot-1", changes, meta);
```

Use `Write`, `Read`, `Delete` and `DeleteContainer` for single changes,
`Info` for metadata and blob sizes and `List` for sorted container names.
An empty array is a blob. A null value in a batch removes a blob and its
backup. Select `StorageVersion.Backup` on read for the previous value.
Handle `NotFound`, `Corrupt`, `Conflict` and `NotEnoughSpace` separately.
The storage write meter counts committed calls and bytes across consumers.
`Budget` exposes the active platform's limits, window and automatic share.
Pass `automatic: true` for checkpoints to reserve room for manual saves.
Retry a `Busy` operation on another frame. The profiler zone is
`framework.storage.commit`.

### Background commits

`CommitAsync` accepts the same arguments as `Commit` and returns a
`Task<PlatformResult>`. Local storage and iCloud documents support it.
A Steam gateway can set `SupportsBackgroundCommits` when its user lookup,
state, read and replace calls are safe on a worker alongside frame calls
and need no engine services. Native gateways opt in with `background_commits`.
The result has the same meaning as for `Commit`, including `NotPersisted`
on the web. A desktop `Ok` follows the file flush, atomic replacement and
directory sync. A write failure leaves the old container in place. If
the replacement is visible but its directory sync fails, the result is
`NotPersisted`. Retry `Persist()` to finish that sync.
If the process ends during publication, reopening finds the previous
container or the new one, with all its blobs and metadata together.
A cloud success reports the provider's acceptance. Check `State` for sync.

On the main thread pass a `StorageBatch` by value to
`Storage::commit_async(user, container, std::move(batch), create, merge, automatic)`.
The returned `StorageCommit::result()` is empty while pending and `wait()`
blocks for the result. Copies of the storage share one writer. It opens
each transaction in submission order, so its backups, budget and changes
include the effects of earlier successful writes. A separate open native
transaction retains its lease. The profiler shows the handoff in
`framework.storage.submit` and publication in `framework.storage.commit`.
`Read`, `Info`, `List`, `Space`, `Sync`, `Persist`, blocking changes and
provider switches wait for outstanding work. Checking `Budget` does not.
The framework delivers completed tasks during frames and when it drains
the writer after suspend and exit handlers, before releasing game code.

`framework.storage` counts file and commit zones for a 6 MB save, holds
the writer through a second submission, checks refusal and order, and
reopens a container after killing the writer process. `framework.platform_game`
checks the managed copy and completion, a provider refusal, suspension
and a session end followed by a fresh process.

## Typed key-value data

```csharp
var keys = PlatformKeyValueStore.Current;
if (keys.Load() == PlatformResult.Ok) {
    var score = keys.GetInt("best", 0);
    keys.SetInt("best", Math.Max(score, roundScore));
    var result = keys.Save();
}
```

Load once per primary user. The store uses the `keyvalue.json` blob of
the `keyvalue` container. It recovers malformed input from the previous
version and preserves that backup during the next save. An unreadable
store stays closed. A newer format opens read-only.
Getters return their supplied default on a type mismatch. Store integers,
booleans, strings, floats, JSON or objects with a generated `JsonTypeInfo`.
`DeleteKey` changes the in-memory set. `Erase` removes the container.
The player attempts a dirty save every second and when the game leaves.

## Lobby screens

`Jage.Framework.LobbyMenus` adds two screens on demand. Call `Open()` for host, find and join. Pass a `LobbyResult[]` with id, host name, player count and limit to `Results` (a limit of 0 shows the name alone; a list that grows during a search keeps the player's choice by its id) and the local id, owner and a `LobbyMember[]` to `Room`. The room shows member names, the owner, ready state and invite, ready, start and leave actions. Start is enabled only for the owner when everyone is ready. Feed actions to your provider through `Action`. Set `Finding` to false for a party that can only host: the entrance hides Find games, the selection, previous, next and join, and Host stays (`framework.project` checks both states). Set `Codes` to true for a party whose games let players in with a code: the entrance adds a field for an address and one for the code, `Address` and `Code` hold what was typed, and Join, or Enter in the code field, sends the id of the chosen game, or 0 while an address stands in its field; choosing in the list or searching again clears the address. `Invitation` puts lines above the members of the room, such as the game's name and its join code; `Left()` clears them. Call `Left()` on departure and `Close()` to dismiss the screen. The Steam party in chapter 29 does this wiring, and the `coop` template's `LanParty` does it in the local network with a join code (chapter 39, "Template coop"). A lost connection returns to the room and shows the localized `jage.lobby.lost` message. Select Ready to rejoin.

Use arrows and Enter or the gamepad directions and confirm. Back in the room requests leave. The initial focus is Host on entry and Ready in the room. Override the built-in English and German `jage.lobby.*` terms in your game's language sources. The documents are `ui/menus/lobby.xml` and `ui/menus/lobby-room.xml`.

## UI evidence and CI gate

`jage::framework::export_framework_evidence` (`jage/framework/evidence.hpp`, `engine/framework/src/evidence.cpp`) hooks into `jage ui evidence --project <dir>` whenever a project or starter folder provides `assets/ui/menus/menus.json` (including `engine/framework/starter` and framework-enabled templates such as `templates/coop`):

- Loads `menus.json`, the project's localization sources with the built-in English and German menu terms, and `StandardSettings` in offline mode to derive `defaultLocale`, `longestLocale` and the active accessibility `options`.
- Extracts every declared menu screen from `menus.json`, merging the framework `reader_tree`, `Feedback` cues and input-layer hint bar into the deterministic manifest under profiler zone `framework.evidence` without fabricating undeclared confirmation dialogs, haptics or screen-reader labels.
- `tools/ci/check_ui_evidence.py` exports UI evidence for `engine/framework/starter`, every enabled template (`settings.framework == true`), and three deliberately broken starter mutations (an unreachable overlapping focus button, a low-contrast button style, and tiny 6 px text). It runs built-in checks on every exported manifest (focus-graph reachability and dead-end checks, WCAG 2.1 AA contrast ratios of at least 4.5:1 for active text and 3.0:1 for changed `:focus` indicators, legible body text height of at least 12 px at 720p scaled by capture height, and screen-reader node coverage), requiring passing templates to pass and each broken fixture to fail with its `focus.`, `contrast.` or `text.` error rule. When an external UI checker executable is configured via `--checker` or `JAGE_UI_CHECKER` (required when `--require-checker` is passed), the script also invokes `<checker> ui-check <dir> --json` and records its verbatim report in `--report`. Software fallback PNG captures draw layout boxes without text glyphs and are not visual text evidence; `tools.ui_evidence_gate` sets a 300 s timeout covering starter, enabled templates, and the three broken fixtures.
- Tests: `framework.evidence` (`engine/framework/tests/test_evidence.cpp`), `tools.ui_evidence_self_test`, and `tools.ui_evidence_gate` (`tools/ci/CMakeLists.txt`).

## Framework release checklist

Games with `settings.framework: true` in `project.json` run the native framework release checklist through `jage framework-release check` (MCP `cli.framework-release`) and the headless probe `framework/release-checklist`. Games without `settings.framework: true` skip cleanly (`status: "skipped"`, exit 0) with zero framework asset or report dependency.

Each enabled game checks five native items plus the release gate report when `--require-release-gate` is passed:
- `framework.menus_and_localization`: validates `ui/menus/menus.json`, menu XML and USS, boot steps, reachable focus navigation and every `loc` and `loc-choices` term across project locales.
- `framework.settings_and_storage`: validates `assets/settings/settings.json` through `StandardSettings::install` when present, or verifies the default `StandardSettings::install` registration when absent.
- `framework.privacy_defaults`: verifies no `consent.json` is bundled in the project tree and validates the `settings.telemetry` keys `privacy.cpp` reads (`selfHostedEu`, `endpoint` via `telemetry::valid_endpoint`, `apiKey`, `controller`, `privacyContact`, `privacyVersion`, `captureErrors`), confirming runtime consent stays opt-in.
- `framework.profile_scene_gate`: verifies every `--scene-report` passed for the target profile with zero failed probes, no probe that was not drawn (one an installed engine skipped for want of its test data blocks nothing and is counted) and a non-empty `probes` array holding passing `framework/controls` and `framework/menu-stack` probes.
- `framework.ui_evidence_gate`: verifies the JSON report exported by `tools/ci/check_framework_release.py --export-ui-evidence` (reusing `tools/ci/check_ui_evidence.py`'s exporter and evaluator, recording `profile`) ended with `status: "pass"` and zero error findings.
- `framework.release_gate`: verifies the JSON report written by `jage release verify --out` (tag, revision, verified depots, zero probe failures).

If `settings.framework` is enabled in the tagged `project.json`, run `jage menu validate` and export the UI evidence with `check_framework_release.py --export-ui-evidence`. Run `jage release verify --out`, then `jage framework-release check --require-release-gate`. Pass `--framework-enabled --framework-checklist` to `jage release steam`. Suites: `framework.release_checklist`, `build.release_gate`, `tools.framework_release_checklist_self_test`, `tools.framework_release_evidence`.
