---
title: Your first 3D game
summary: Unpack JAGE, create a project from the 3D game template, press Play and build an app for your machine.
category: getting-started
level: beginner
minutes: 25
---

# Your first 3D game

In this guide you go from nothing to a running 3D game. You unpack JAGE, create a project from the **3D game** template, look around the scene in the editor, change a value, add a light and a camera, press Play, and build an app you can start without the editor.

Do you want to make your game together with a coding agent such as Claude Code or Codex? [Make a game with a coding agent](12-coding-agents.md) shows how to connect one.

You need about 25 minutes and one of these machines. Where a step has no button, the guide names the command that does the same.

| Machine | What it needs |
|---|---|
| Mac | An Apple chip (M1 or newer) and macOS 15.4 or newer |
| Windows PC | Windows 11, or Windows 10 from version 1909 on, a processor from 2013 or newer (with AVX2) and a graphics card with Direct3D 12 and Shader Model 6.6 |
| Linux PC | An x86-64-v3 processor with AVX2, glibc 2.31 or newer, X11 or Xwayland, and a Vulkan 1.3 loader and graphics driver |

You need nothing else to play in the editor and to build an app that starts on your own machine. For an app you can give to players, check which tools you need in [Get the tools for a build](#get-the-tools-for-a-build).

## Step 1: Unpack JAGE

JAGE comes as one archive for each system. It holds the whole engine, so there is no installer and no account, and nothing is downloaded later.

On macOS:

1. Double-click `JAGE-<version>-macos.zip` in your Downloads folder. You get the app `JAGE`.
2. Drag `JAGE` into your Applications folder. Do this before you start it.

> [!WARNING]
> Do not start `JAGE` from the Downloads folder. macOS then runs it from a hidden place that changes with each start, and your projects would remember that place.

On Windows:

1. Right-click `JAGE-<version>-windows.zip` and choose **Extract All**. You get the folder `JAGE`. The text `README.txt` in it says what the files are.
2. Move the folder `JAGE` where you want to keep it. Keep its content together.

On Linux, extract `JAGE-<version>-linux.tar.xz` with your file manager. In a terminal, use `tar -xf` followed by the file name. Move the whole `JAGE` folder to a place where you can run programs. The text `README.txt` in it says what the files are.

## Step 2: Start it

1. On macOS, open your Applications folder and double-click `JAGE`.
2. On Windows, open the folder `JAGE` and double-click `JAGE.exe`. If Windows says that it protected your PC, it does not know JAGE yet: choose **More info**, then **Run anyway**. The first start then shows a small window about the files by Microsoft in JAGE: read it and choose **Accept**. It does not come back.
3. On Linux, open the folder `JAGE` and run the program `JAGE`, or open a terminal in that folder and run `./JAGE`. If it names a missing library or driver, install it with your system's package manager and start JAGE again.

While JAGE loads, a small window shows a picture with the logo, the version and a bar that grows. It goes when the editor's window is there.

On Linux, run `./JAGE --install-desktop` in that folder if you want JAGE and its icon in your application menu. It prints the path of the entry it creates for your account. Run it again after you moved the folder or unpacked a newer version: it replaces its own entry. Starting JAGE on its own leaves the menu alone.

The editor opens with its start view: **New project** on the left, **Open project** and **Recent projects** on the right.

> [!NOTE]
> The command line is in there too, for whoever wants it: `JAGE.app/Contents/Resources/engine/bin/jage` on macOS, `JAGE\engine\bin\jage.exe` on Windows and `JAGE/engine/bin/jage` on Linux.

## Step 3: Create the project

1. Click the **3D game** card. Its text reads "Walk around with a third-person character." You can also use the arrow keys to choose a card before you click in a field.
2. Type a name, for example `Glimmer`. It names the project's folder and later your app. Your game's code gets a name made of its letters and digits.
3. Look at the folder below the name. The default is `JAGE Projects` in your home folder. Click **Choose...** to pick another one. The line below shows the project folder that results. On Linux your desktop's own window asks for the folder. Where the desktop has none, JAGE shows a list: click a folder, press `Enter` to go into it, then click **Choose**.
4. Click **Create project** or press `Enter`. To use the suggested name and folder, you can press `Enter` as soon as the start view opens.

![The start view with the cards 3D game, 2D platformer, Online co-op game and Empty project, the fields Name and Folder, and the button Create project](pictures/01/new-project.png)

JAGE writes the project and opens it. The status bar shows how your code compiles, which takes a few seconds the first time.
Until then, the Inspector keeps the cube's **Spinner** settings as data. If you opened the project without an automatic build, choose **Tools > Sync Script Components** to see its fields. The Console lists any component the code still does not declare.

To open the project again, start JAGE and click its row under **Recent projects**.

## Step 4: Look around the editor

The editor opens on the scene `main`. A short tour starts by itself with seven cards. Read each one, or click **Skip the tour**. Some cards wait for you to press Play, press Stop or change a value.

The window has these parts.

![The editor with the 3D game template: menu bar and toolbar on top, Hierarchy on the left, Scene view in the middle, Inspector on the right, Project panel below](pictures/01/editor.png)

| Part | What it shows |
|---|---|
| Menu bar | File, Edit, Entity, View, Play, Tools, Window and Help. On macOS it is the menu bar at the top of the screen, on Windows and Linux the first row of the window. A grey row says in its tooltip why it cannot run now. |
| Toolbar | Undo, Redo and Save on the left, then the active scene as a drop-down with the open scenes and the others of the project. Play, Play From Scene View, Pause and Step in the middle. The **Commands** button opens the Command Palette. |
| Hierarchy | Every object of the open scenes as a tree, below a row for each scene. The active scene is bold, a star marks unsaved changes. The **+** button creates an object. Use **Entity > Prefab** (**Create Prefab**, **Open Prefab**, **Apply Prefab**, **Revert Prefab Overrides**, **Unpack Prefab**, **Replace with Prefab**) to author prefabs. |
| Scene | The 3D view of the scene you edit. |
| Game | Your game as the player sees it. When you press Play it comes to the front and your game runs in it with the keyboard and mouse. |
| Inspector | The values of the selected object, one block per component. Use a component's menu button or right-click its header (**Copy Component**, **Paste Component as New**, **Paste Component Values**, **Reset**, **Move Up**, **Move Down**, **Remove Component**), right-click any field (**Copy Value**, **Paste Value**, **Reset to Default**), or expand the prefab **Overrides** list to apply or revert individual overrides. |
| Project | Your assets, with **Prefabs** and **Scripts** folders. Use **+** or right-click **Create** to create folders, materials, volume profiles, sound groups, scenes, prefabs, prefab variants, UI files and C# scripts (**File > New Asset** makes folders, materials, scenes, prefabs and C# scripts), or drag an entity from the Hierarchy into a folder to turn it into a prefab. `F2` renames the selected entry: scenes, prefabs and data that name it follow, and the editor lists the scripts that still use the old name before it goes on. |
| Console | What the engine and your game report. Search it, filter it, and click an entry for its whole text and stack. |

The **Window** menu lists every panel; a check mark shows the open ones. Panels also open with `Cmd+1` to `Cmd+9` (macOS) or `Ctrl+1` to `Ctrl+9` (Windows). `Cmd+K` or `Ctrl+K` opens the Command Palette, where you type a command name and press `Enter`.

Find these objects in the Hierarchy of the 3D game template.

- `Walker` is the character. Its child `Figure` is the figure you see.
- `Follow` is the virtual camera that tracks it.
- `Camera` shows the game.
- `Subtitles` displays captions from a sequence.
- `Sun` is a directional light.
- `Cube` is the turning cube. Its child `Box` is the shape.
- `Ground` is a large slab with its child `Slab`.
- `PostProcessing` grades the final image.
- `Hud` shows the text on screen.

## Step 5: Move around the scene

Click the **Scene** tab. Move the mouse over the view and use these controls.

| Action | How |
|---|---|
| Look around | Hold the right mouse button and move the mouse. On a Mac `Control` and the left button do the same, here and in the two rows below |
| Fly | Hold the right mouse button and press `W`, `A`, `S` and `D`. `Q` sinks, `E` rises, `Shift` is three times faster. Keep a key down and you speed up |
| Change the flying speed | Turn the mouse wheel while you hold the right mouse button, or type a speed in the bar above the view (in a narrow window behind the bar's button with three dots) |
| Orbit | Hold `Alt` and drag with the left mouse button |
| Pan | Drag with the middle mouse button |
| Zoom | Turn the mouse wheel |
| Select | Click an object |
| Open the menu of an object | Click it with the right mouse button and let go without moving (on a Mac also with two fingers, or hold `Control` and click). It has Duplicate, Delete, Drop to Ground, Prefab, Edit Material and more. **Select** lists all objects under the pointer |
| Make something at a place | Click the empty ground with the right mouse button and choose what to create |
| Frame the selection | Press `F` |
| Hide an object while you work | Click the eye in its Hierarchy row, or drag from it over other rows to hide those too. Hold `Alt` to hide everything else. The game still shows the object |
| Click through an object | Click the lock in its Hierarchy row |
| Set an object on a slope or a roof | Choose the Move tool, hold `Shift` and drag the square in the middle of the gizmo onto the surface |
| Drop an object to the ground | Press `End` (or choose **Entity > Drop to Ground (Align to Normal)** to tilt onto slopes; buoyant objects land on water while others sink to the seabed) |
| See colliders, water and splines of every object | Choose **All** in the **Helpers** menu above the view. **Selected** shows them for the selected object alone |
| See fog, clouds, particles and post-processing in the Scene view | Click **Effects** above the view, or check single ones in the list behind its arrow. The **Game** tab always shows them |
| Work in an even light | Click **Scene light** above the view, so that it says **Neutral light** |
| Join two objects at a corner | Hold `V`, drag a corner of the selected object onto a corner of the other one |
| Select an object behind another | Click the same spot again |
| Cut, copy, paste | `Cmd+X`, `Cmd+C`, `Cmd+V` (macOS) or the same with `Ctrl`, or the **Edit** menu |
| Put several objects under one parent | Select them and choose **Entity > Group** (`Cmd+G` or `Ctrl+G`), then type its name |
| Align or distribute several objects | Select them and choose **Entity > Align** or **Entity > Distribute** (one Undo reverses the whole move; locked objects stay put) |
| Take a picture of the Scene view or the Game view | Click the camera button in its bar, or press `Cmd+Shift+K`. The picture is in the clipboard and in your pictures folder under `JAGE`. The arrow beside the button sets the size and whether the grid and gizmos are in it |
| Move an object or camera to match the Scene view | Select it and press `Cmd+Shift+F` (or choose **Entity > Align to View**) |
| Move the Scene view to a camera or object | Select it and choose **View > View to Selection** (or **Entity > View to Selection**) |

Click the cube. Its row is highlighted in the Hierarchy and its components appear in the Inspector.

![The cube selected: outlined in the Scene view, highlighted in the Hierarchy, its Transform, Collider and Csg Combine blocks in the Inspector](pictures/01/cube-selected.png)

## Step 6: Change a value

1. Select `Cube` in the Hierarchy.
2. In the Inspector, find the `Transform` block. Set the second `position` value, `y`, to `1.5`. The cube rises. The guides write the names of values as files and scripts do. The Inspector shows them with capitals and spaces: `position` is **Position**, `near_plane` is **Near Plane**.
3. Press `W` with the pointer over the Scene view. Arrows appear on the cube. Drag one to move the cube along that axis. `E` shows rotation rings and `R` shows scale handles.
4. Press `Cmd+Z` (macOS) or `Ctrl+Z` (Windows) to undo a move. Press `Escape` while you still drag and the object goes back to where it was.
5. Press `Cmd+S` (macOS) or `Ctrl+S` (Windows) to save the scene at once. The status bar counts your edits.

![The Transform block of Cube with 1.5 in the Y field of Position](pictures/01/cube-position.png)

A `*` after the scene name in the toolbar marks unsaved changes. Only a save changes the scene file. Five seconds after your last change the editor also keeps a recovery copy beside it, but never while the game runs. If the editor ends without a save, the next start offers to recover that copy. Closing with unsaved changes asks whether to save them. A version you replace or discard stays in the project for a while: `project.recover` lists and opens it.

## Step 7: Light the scene with a lamp

The template already has a light: `Sun`. Select it and change the second `rotation` value in its `Transform`. The shadow of the cube swings round the ground.

Now add a lamp of your own.

1. Click **+** in the Hierarchy and pick **Point Light**. A light appears where the Scene view looks, drawn as a small marker, and is selected.
2. Click the name field at the top of the Inspector, type `Lamp` and press `Enter`.
3. In the `Transform` block, set `position` to `2`, `2`, `2`.

![The object Lamp selected: its marker and range lines in the Scene view, its Transform and Light blocks in the Inspector](pictures/01/lamp.png)

Look at `intensity` in the `Light` block: 500000 candela is not a typo. The template's camera is exposed for a sunny day (`ev100` 15), and next to the sun you could not see the 60 watt bulb of a living room. The editor picks a value that shows at the exposure of your scene, so a lamp made in a night scene starts far lower.

The same list is in the menu **Entity > Create**, with cubes, spheres, planes, cameras, sounds, post-processing volumes, reflection probes and decals.

![The Entity menu with Create open: Empty, the shapes, the lights, the cameras and the sound source](pictures/01/create-menu.png)

> [!TIP]
> `Cmd+D` or `Ctrl+D` duplicates the selected objects and selects the copies. Duplicate `Lamp` and move the copy for a second light, or hold `Option` (`Alt` on Windows) while you drag the move gizmo to drag a copy at once. With several objects selected the Inspector changes all of them, and `Cmd+C` and `Cmd+V` (`Ctrl+C`, `Ctrl+V`) copy and paste them.

## Step 8: Know your camera

Select `Camera`. Its `Camera` block holds the field of view `fov`, the clip planes, `priority` and the exposure settings.

1. Select `Follow`, scroll down in the Inspector to its `VirtualCamera` block and set `fov` to `70`. The Scene view does not show it, because the Scene view has its own camera. The change shows when you press Play.
2. To add a second camera, click **+** and pick **Camera**. It stands where the Scene view stands. Rename it to `Camera2` and set `priority` in its own `Camera` block to `1`.
3. `Follow` moves whichever camera renders the game, so `Camera2` tracks the walker as well. To see the game from where `Camera2` stands, select `Follow` and clear the box beside its name in the Inspector.

The enabled camera with the highest `priority` renders the game. To return to the first camera, select `Camera2` and clear the box beside its name, then turn `Follow` on again.

## Step 9: Press Play

1. Click the **Play** triangle in the middle of the toolbar, or press `Cmd+P` (macOS) or `Ctrl+P` (Windows and Linux). ![The toolbar buttons Play, Play From Scene View, Pause and Step](pictures/01/toolbar.png)
2. The first Play compiles your game's C#. The toolbar shows `Compiling C# for Play` with a **Cancel** button. A Play with unchanged code starts at once, and the Console reads `reused` instead of `compiled`. A start after you changed a shader also prepares it. While Play starts, the toolbar and the views name the step it is in, for example `Play starts: preparing the shaders, 41 of 180`, and **Cancel** or `Escape` takes the Play back. The game does not wait for all of them: an object whose shader is still in the making stands in a plain surface and gets its real look a moment later.
3. The **Game** view comes to the front and takes your keyboard and mouse at once: keys, clicks and typing go to your game, and the editor's single-key shortcuts wait. The cube turns, and the HUD shows the angle in degrees.
4. Use WASD to move the walker and the arrow keys to look around. Press `Space` to jump and hold `B` to turn the cube four times faster. Press `V` to fly and again to follow the walker.
5. Press `Shift+Esc` to give the keyboard and mouse back to the editor while the game keeps running; click into the Game view to give them to the game again. That click also reaches your game's UI. To keep the editor's keys when Play starts, turn off **Focus on Play** in the Game view's bar.
6. In the **Game** tab click **Pause**, then **Select**. Click the cube and change **Transform** > **Position** in the Inspector. The cube moves while the clock stands still. Click **Step** for one simulation step. Choose **1/2x** and **Resume** to watch the game at half speed. Turn off **Select** to send clicks to your game again.
7. Click the highlighted **Play** button again, or press `Cmd+P` or `Cmd+Shift+P` (macOS), `Ctrl+P` or `Ctrl+Shift+P` (Windows and Linux). These Play shortcuts work while the game has the keyboard.
8. To test one place, move the Scene view there and click **Play From Scene View**, the button right of Play, or press `F5`: the game starts there. Or right-click a point in the Scene view and choose **Play From Here**.

![The Play button lit and the Game view running: the character and the cube, the angle in degrees on top, the keys below](pictures/01/game.png)

To save a picture of the whole editor from the project folder, run `jage editor . --headless --show game --scale 2 --screenshot editor.png`. The **Free** preset draws at two pixels per point in the Game tab. Use `--show viewport` for the Scene view with your loaded Edit Mode systems.

Select the cube during Play. In the Inspector, watch **Transform** > **Rotation** and **Spinner** > **Angle** change as it turns. Pause freezes the numbers. **Step** shows the next step.

Changes you make in the editor while the game runs are discarded when you stop. Undo takes back single ones while it still runs.

To keep a value you found while playing, look for it in the Inspector: every value you changed in this Play is marked. Right-click it and choose **Keep After Stop**, or choose the same in the component's menu for all of its changed values. When you stop, the editor writes the values you entered into the scene and says how many. A change the game made after your edit leaves the kept value alone. One **Undo** takes them all back. Objects you made while playing always go.

> [!NOTE]
> If your code has an error, Play refuses to start. The Console lists the compiler's lines, one per entry.

To judge how quickly a turn reaches the screen, stop Play and open the project in its own window.
On macOS or Windows with a fixed refresh rate, run `jage play . --vsync on --late-input on`
from the project folder. Try the arrow keys, close the window and repeat with `--late-input off`.
The editor keeps its own timing during Play.

## Step 10: Build an app for your machine

A build turns your project into a program that runs without the editor.

### Get the tools for a build

Playing in the editor and making a **test build** need no extra tools. A test build lets you try the app on your own machine. The **Build** panel turns **Test build** on by itself when the tool below is missing.

For a finished game, install the tools for your machine once.

| Machine | Tool | Download |
|---|---|---|
| Mac | Apple's Command Line Tools | about 0.9 GB |
| Windows PC | [Build Tools for Visual Studio 2022](https://aka.ms/vs/17/release/vs_BuildTools.exe) with the workload **Desktop development with C++** | about 2 GB, about 7 GB on the disk |
| Linux PC | Clang and the system's C development files | On Ubuntu run `sudo apt-get install clang` in a terminal. On Fedora run `sudo dnf install clang`. |

On a Mac, run this line in a terminal and accept Apple's licence in the window that opens.

```sh
xcode-select --install
```

On Windows, start the installer. Windows asks for an administrator, and **Continue** accepts Microsoft's licence terms. Tick **Desktop development with C++** and click **Install**. A Visual Studio 2022 or newer with that workload does the same job.

You cannot install it on this PC? Leave **Test build** on. A test build needs no download and no administrator.

To check the result, run `jage doctor --platform macos`, `jage doctor --platform windows` or `jage doctor --platform linux` in a terminal, once `jage` is on your PATH (below). Look for `ok` on the `native-compiler` line on Linux or the `native-linker` line on macOS and Windows.

> [!NOTE]
> The engine brings the shaders of its templates ready for the Mac. A finished game with shaders of its own also needs Xcode from the App Store (3.2 GB, version 27.3 asks for macOS 26.6 or newer) and Apple's Metal toolchain (0.8 GB). The build names those shaders and the two steps. A test build does not need them.

### Build and start it

1. Press `Cmd+B` (macOS) or `Ctrl+B` (Windows and Linux) for **Build And Run**, or open **Window > Build** and click **Build** or **Build & Run** (you can also press `Cmd+K` or `Ctrl+K`, type `Build Project` and press `Enter`).
2. Watch progress in the **Build** panel. The editor stays responsive while the build runs, and you can stop it with **Cancel**. The first build takes the longest: about one minute on a Mac and one to two minutes on a small Windows PC, longer when you have changed shaders or materials. Later builds are faster.
3. When the build finishes, **Build And Run** starts the app and streams its lines to the **Console**. In the **Build** panel, click **Show in Finder** (macOS) or **Show in Explorer** (Windows) to open the output folder.

![The Build panel after a build: the buttons Build and Build & Run, the folder the build went to and the button Show in Finder](pictures/01/build.png)

The build writes into the folder `builds/<platform>` of your project. On macOS you find `Glimmer.app` in `builds/macos`. On Windows you find `Glimmer.exe` in `builds/windows`. On Linux run `./builds/linux/Glimmer` from your project folder. The program has the name of your game, and on Windows and Linux it needs the files beside it: give the whole folder away.

You can run the same build from a terminal in the project folder.

```sh
jage build . --platform macos --out builds/macos
```

On Windows, use `--platform windows --out builds/windows`. On Linux, use `--platform linux --out builds/linux`. For a test build without Clang on Linux, run this command.

```sh
jage build . --platform linux --development --coreclr --out builds/linux
```

The build folder belongs to the build: each build removes the files in it that it did not write, so keep your own files elsewhere. The build takes a new folder, an empty one, or one it built into before, also after you move or copy the project (it leaves the small files `.jage-build` and `.jage-build.lock` there, and gives your project an `id` in `project.json` once). It refuses any other folder, your project folder and your home folder, and that folder keeps all its files. Two builds into one folder at once are refused too: wait for the first to end.

### Put your name in the credits

Your game already has a credits page. Press `F1` while it runs. It shows the title of your game, the people who made it and the line "Made with JAGE Engine" with the logo. `Escape` closes it.

Open `assets/ui/credits.json` in a text editor and replace the names.

The licences of the software inside your game are in the file `THIRD_PARTY_NOTICES.txt`. Every build writes it beside the game. Give it away with every copy.

What a template brings, its code, its scenes and its pictures, is under the Apache License 2.0 like the engine. You may use it and change it in your own game, also in a game you sell. The built game carries the notice this licence asks for by itself, in that file. If you pass on the project's own files, for example as a new template, put the file `LICENSE` from the engine's folder `share/jage` with them.

To see which engine built a game, ask the build.

```sh
jage build info builds/macos
```

### Put jage on your PATH

The command `jage` is the engine's own program. Put its folder on your PATH once.

On macOS, add this line to your shell profile, for example `~/.zshrc`. It names the app in your Applications folder.

```sh
export PATH="/Applications/JAGE.app/Contents/Resources/engine/bin:$PATH"
```

On Linux, add the full path of `JAGE/engine/bin` to your shell profile. For a folder in your home directory use `export PATH="$HOME/JAGE/engine/bin:$PATH"`. If you selected an installed engine with `jage engine use`, its default folder is `$HOME/.local/share/jage/engines/current/bin`.

On Windows, add the folder `engine\bin` of your `JAGE` folder to the `Path` variable of your account. Open **Settings** and search for `Edit environment variables for your account`.

If you selected an installed engine with `jage engine use`, the folder is `$HOME/Library/Application Support/JAGE/engines/current/bin` on macOS and `%LOCALAPPDATA%\JAGE\engines\current\bin` on Windows.

Open a new terminal and run `jage version` to check it.

> [!WARNING]
> Choose your own system as the target for this guide. If the build stops, it names what your machine lacks. `jage doctor` in a terminal lists every check with its fix.

## Replace or remove JAGE

Your projects are not inside JAGE. They stay where they are when you replace it or remove it.

### Replace it with a newer version

1. Close JAGE.
2. Make a copy of your project folders. An older JAGE cannot always read what a newer one saved.
3. Delete the old app `JAGE` (macOS) or the old folder `JAGE` (Windows and Linux). Do not unpack the new one over the old one.
4. Unpack the new archive and move it to the same place, as in [step 1](#step-1-unpack-jage).
5. Start JAGE. Your settings and the list of your projects are still there.

### Remove it

1. Close JAGE.
2. Delete the app `JAGE` (macOS) or the folder `JAGE` (Windows and Linux).
3. If you added a Linux menu entry, delete `~/.local/share/applications/io.jage.engine.desktop` or the file printed by the command.
4. Delete the folders of the table if you want nothing to stay behind.

| What stays | On macOS | On Windows | On Linux by default |
|---|---|---|---|
| Settings, the list of your projects and the logs | `~/Library/Application Support/JAGE` | `%APPDATA%\JAGE` | `~/.local/share/jage` |
| Prepared files, which JAGE makes again when it needs them | `~/Library/Caches/JAGE` | `%LOCALAPPDATA%\JAGE` | `~/.cache/jage` |

On macOS, choose **Go > Go to Folder** in the Finder and paste the path. On Windows, paste the path into the address bar of the Explorer.

If you installed engines with `jage engine install`, run `jage engine list` and remove those engines with `jage engine remove` first.

The folder `JAGE Projects` in your home folder holds your games. Delete it only if you do not want them any more.

## When something goes wrong

### JAGE ended by itself, or something looks wrong

The editor writes a log. Choose **Help > Show Logs** to open its folder.

| File | What it holds |
|---|---|
| `editor.log` | The editor that runs now |
| `editor-prev.log` | The editor you had open before |

1. After a crash, start JAGE once and choose **Help > Show Logs**.
2. Copy `editor-prev.log` to another folder before you start JAGE again. Each start replaces it.
3. Choose **Help > About JAGE Engine** and select **Copy**. That copies your version and your system. On macOS, press Cmd+K, type `About JAGE Engine` and press Enter instead.
4. Send the log and the copied lines to [support@jage.io](mailto:support@jage.io). Write what you did last.

The log names folders of your computer and lines your game printed. Read it before you send it.

If JAGE does not start at all, open the folder by hand: `~/Library/Application Support/JAGE/logs` on macOS, `%APPDATA%\JAGE\logs` on Windows, or `~/.local/share/jage/logs` on Linux by default.

### The disk is full

JAGE says `its disk is full` and names the file it could not write. Free some space on that disk, then do the step again.

### Every start takes long

The first start of a game takes longest, because JAGE makes its own version of your textures, models and sounds. It keeps them in the folder `cache/derived` of the project, and the next start makes only what you changed.

If your disk is almost full, JAGE cannot keep all of it and makes the rest again at every start. Run this in the project's folder to see how much the folder holds, how much your game uses and whether the disk has room:

```sh
jage doctor --project .
```

A large game may use more than the folder's limit. The Console then shows a line to write into `project.json`. The game starts as fast without it, but with it going back to an earlier state of a file costs no time.

### A download does not work

JAGE from the archive needs no download to make and play a game. Extra engine parts and packages do need the internet.

JAGE connects directly. It does not use a proxy server, which some companies and schools have. If a download fails there, use another network.

## Keep several engine versions

If you have a full engine package, you can install it alongside your current engine. In a terminal, replace the example file name with the path to your package.

```sh
jage engine install --from JAGE-example.jageexport --use
jage engine list
```

The list shows each installed engine and its commit. Use `jage engine use` followed by a commit to choose which one runs from the installed engines' `current/bin` folder. An app you unpacked from a zip keeps its own engine.

## Keep a project on its engine

`project.json` names the engine your project is made with, so everybody who opens it uses the same one. Another engine does not open the project by itself: it tells you the version the project needs.

To move the project to the engine you have open, or to name one in an older project that has none:

1. Save your work and commit it.
2. Choose **File > Update Project to This Engine**, or run `jage project update` in the project folder. `jage project update --dry-run` shows the changes first. The update brings the scenes along, writes the physics materials of older colliders and lists what it could not keep as it was.
3. Commit the changed files. The project now needs this engine everywhere, on your build server too.

## Use a template from your team

If you have a separate template checkout, point JAGE at the folder that holds both `template.json` and `project.json`. For example, from the parent of `starters`, run `jage new Cove --template ./starters/coast --check`. When the check returns `ok` true, run `jage new Cove --template ./starters/coast`. This creates `Cove` and leaves the installed templates alone.

## Try a game with menus

From the folder where you keep projects, create a second game with the optional framework.

```sh
jage new Harbour --framework
cd Harbour
jage script build .
jage play .
```

JAGE brings the shaders of a new game compiled, so it starts at once. After you changed a shader or a material, the next start prepares what is new and shows under the logo how many are left.

1. Choose **Options**, lower the music volume, then choose **Back**.
2. Choose **Play** to start the game. Press Escape, press Start on a gamepad or click or tap **Pause**.
3. Choose **Resume** to continue. Pause again and choose **Quit**. The first selection is **Cancel**. Choose **Quit** again to exit.
4. Run `jage play .` again. Open **Options** to check that the music volume stayed where you set it.
5. Choose **Credits** to see the credits page. Its names are in `assets/ui/credits.json`.

Change the buttons in `assets/ui/menus/main.xml` and their actions in `source/Menus.cs`. The [framework chapter](../manual/51-framework.md) explains how to add a screen to an existing game.

## Where to go next

The same documentation comes with JAGE: open it at any time, also without internet, from **Help > Manual** in the editor. For AI assistants in a chat or code editor there are `llms.txt` (an index of every guide, API page and manual chapter in Markdown) and `llms-full.txt` (the complete documentation in one text), both also installed in `share/jage/docs`.

- [Bring a Blender model into your game](02-blender-models.md) puts your own 3D art into the scene.
- [Write gameplay in C#](03-csharp-scripting.md) shows how the spinning cube works and how to write your own behaviour.
- [Build a UI and a HUD](04-ui-and-hud.md) changes the text on screen.
- [Lighting, materials and post-processing](05-lighting-materials.md) goes deeper than the sun and a lamp.
- [Physics, audio and shipping](06-physics-audio-build.md) covers falling crates, sound and builds for macOS, Windows and Linux.
- Open **Preferences** (`Cmd+,` on macOS, **Edit > Preferences** on Windows and Linux) to tune autosave, fly speed, Scene view colours, external tools and custom keyboard shortcuts.
- [The editor chapter](../manual/14-editor.md) shows how to find objects, commands and settings.
- [Your first game, in detail](../manual/39-first-game.md) follows one change through the game and shows the other templates.
- [Build, pack and patch](../manual/28-build.md) covers every platform, signatures and publishing.
