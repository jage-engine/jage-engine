---
title: Physics, audio and shipping
summary: Make the ground solid, drop a crate, move a character, play sounds through buses and build for macOS, Windows and Linux.
category: user-guide
level: intermediate
minutes: 45
---

# Physics, audio and shipping

This guide drops a crate onto the template's ground, gives the world sound, and ends with a build for each platform. You need the project from [Your first 3D game](01-quickstart.md). The steps with a terminal assume `jage` is on your PATH, which [the first guide](01-quickstart.md#put-jage-on-your-path) explains.

## Step 1: See why the ground is solid

A body in JAGE is data. An object with a `Collider` is solid. An object with a `Collider` and no `RigidBody` is a static body: it never moves, and other bodies land on it.

The template's ground is solid already. It is a flat greybox, and its collider takes the greybox's own shape.

1. In the **Hierarchy**, select `Ground`.
2. Look at the `Collider` block in the Inspector. Its shape is `Csg`, so it follows the shape of the greybox.
3. Look at the `CsgCombine` block. Its `collider` is `Exact`, so the collider has the greybox's triangles.

![The Inspector of Ground: the Collider block with the shape Csg and the Csg Combine block with the collider Exact](pictures/06/ground.png)

For a model or another object without a `Collider`, press `Cmd+K` or `Ctrl+K`, type `Add Collider` and press `Enter`. The command fits a box to what the object and its children draw. An object that draws nothing gets a box of 1 by 1 by 1 metre. You get the same box when you click **Add Component** in the Inspector and choose `Collider`. In the Inspector, change `size` and `center` of the `Collider` for another box, or `shape` for a `Sphere`, a `Capsule` or a `Cylinder`.

A shape you make with **Entity > Create**, such as a Plane or a Cube, is solid from the start. Its `Collider` has the form of the shape. If everything should pass through it, remove its `Collider`.

A shape you make or drag below another shape has no `Collider` of its own, because the upper one holds the result of both.

The Scene view draws colliders as wireframes. Triggers draw in cyan.

The ground also carries the world's navigation: creatures walk on the static colliders of a scene that has `NavSettings`, as this one does.

For a squad, add a NavFormation to each follower and set its leader and local offset. For a board or travel map, try `jage nav graph map.json --flow` with `{"kind":"grid","width":4,"costs":[1,9,1,1,1,1,1,1],"from":0,"to":3}` in map.json. The route goes around the expensive cell. Use Nav.BuildFlow to share those directions among units with the same goal. Chapter 47 covers hex cells and one-way links too.

## Step 2: Drop a crate

1. Select `Cube` and press `Cmd+D` or `Ctrl+D` to duplicate it. Select the copy and name it `Crate` in the Inspector.
2. The copy still has a `Spinner` block, which keeps turning it. Click the trash icon in the header of that block to remove it. If you followed [Write gameplay in C#](03-csharp-scripting.md), remove the `Bob` block too, because it keeps setting the height.
3. In the `Transform` block, set `position` to `3`, `5`, `0`. The crate hangs in the air beside the cube.
4. Press `Cmd+K` or `Ctrl+K`, type `Add Rigid Body` and press `Enter`. The command adds a `RigidBody` that is `Dynamic`.
5. Look at the `Collider` block. The crate has it from the cube, and its `size` of `1.5`, `1.5`, `1.5` fits the drawn shape. An object without a `Collider` gets a fitting one from the command in step 4.
6. Press **Play**. The crate falls and comes to rest on the ground.

![The Inspector of Crate with the position 3, 5, 0 and the trash icon in the header of each block, the Spinner block last](pictures/06/crate.png)

The command `Drop to Rest` in the palette settles the selected objects under gravity inside the editor. All objects move as one edit, and `Cmd+Z` or `Ctrl+Z` takes it back.

Gravity is 9.81 metres per second squared downwards. Your project can set another value in `project.json` under `settings.physics.gravity`.

## Step 3: Tune bodies and colliders

The block `RigidBody` holds how a body moves.

| Field | What it does |
|---|---|
| `motion` | `Static` never moves. `Kinematic` follows its `Transform` and pushes others. `Dynamic` is simulated. |
| `mass` | In kilograms. `0` takes density times volume from the colliders. |
| `gravity_scale` | Multiplies gravity for this body. |
| `linear_damping`, `angular_damping` | The share of speed a body loses each second. |
| `quality` | `Continuous` stops fast bodies from passing through thin walls. |

The block `Collider` holds the shape and its surface.

| Field | What it does |
|---|---|
| `shape` | `Box`, `Sphere`, `Capsule`, `Cylinder`, `Convex`, `Mesh`, `Heightfield` or `Csg`. |
| `size`, `center` | The full extents and an offset in the object's space. A sphere uses the diameter in `x`. For `Mesh` and `Convex`, `size` is a scale. A new `shape` sets both fields: to the mesh as it is, or to a fitted box again. |
| `material` | A physics material: how much the surface grips (`friction`, 0 to 10), how bouncy it is (`restitution`, 0 to 1) and what it sounds like (`surface`). Empty is friction 0.5 and no bounce. |
| `trigger` | Reports overlaps and never pushes. |
| `layer`, `collides_with` | One of 16 layers, and the mask of layers it hits. |

A physics material is a small file, `<name>.physicsmaterial.json`. Make one with `physics.material.define` (for example `jage edit physics.material.define --project . name=ice friction=0.05 surface=ice`), then pick it in the collider's `material` field. Selecting the file in the Project panel shows its three fields. A project from before physics materials still opens; run `physics.material.migrate` once to turn its colliders' old friction and restitution into material files.

A body's shape is every collider on its object and on its children that are not bodies themselves. Several colliders on one body make a compound shape.

An object moves under physics only while the game runs. In Edit Mode its position stays where you put it.

## Step 4: Move a character

A **character motor** moves a capsule through the world with JAGE Engine's walking rules: it slides along walls, climbs steps and slopes, stays on the ground and jumps.

The template's `Walker` is such a character, with controls of its own. In this step you make a second one and drive it yourself.

1. Pick the object that is the character: the root of a model you placed (see [Bring a Blender model into your game](02-blender-models.md)), or a new empty object named `Player`.
2. Add the components `Transform` and `CharacterMotor` where the object lacks them. The `position` of the object is the **lowest point** of the capsule, so `y` is `0`, the top of the ground. Set `position` to `1`, `0`, `2`, a free place beside the cube.
3. Look at the `CharacterMotor` block. These are the values you tune.

| Field | Default | What it does |
|---|---|---|
| `walk_speed`, `run_speed`, `sprint_speed` | 2, 4, 6 | Speed in metres per second. |
| `jump_height` | 1 | Metres a jump rises. |
| `step_height` | 0.4 | The highest edge it steps onto, in metres. Higher walls stop it. |
| `max_slope` | 50 | The steepest slope in degrees it walks up. |
| `radius`, `height` | 0.28, 1.73 | The size of the capsule in metres. Set `height` to the height of your figure. |
| `drawn_on_ground` | on | The picture stands on the ground, although the capsule keeps a small gap to it. |

If you write the block into a scene file by hand, give it `"$v": 3` as its first entry. A block without `"$v"`, `"CharacterMotor": {}` too, counts as one of the first version: a missing `height` is 1.9063746 m there, and the figure hangs 2.5 cm above the ground. The editor writes `"$v"` for you.

The motor does not read the keyboard. Your code calls it once per step with the input. Add a system to your project, in the way of [Write gameplay in C#](03-csharp-scripting.md), and register it in `Game.cs`.

```csharp
using Jage;
using Jage.Components;
using Jage.Input;

namespace Glimmer
{
    // Walks your own CharacterMotor with W, A, S and D. Hold Left Shift to sprint. Space jumps.
    public sealed class WalkSystem : ISystem
    {
        private Query _walkers;

        public void Declare(SystemBuilder b) => b.Name("Glimmer.walk").Doc("moves the player's CharacterMotor from the keyboard");

        public void OnCreate(World world) => _walkers = world.Query<CharacterMotor>();

        public void OnUpdate(ref SystemContext ctx)
        {
            Keyboard keys = Keyboard.Current;
            var input = new MotorInput
            {
                x = Physics.StickX((keys[Key.D].IsPressed ? 1f : 0f) - (keys[Key.A].IsPressed ? 1f : 0f)),
                y = (keys[Key.W].IsPressed ? 1f : 0f) - (keys[Key.S].IsPressed ? 1f : 0f),
                yaw = 180f,
                gait = keys[Key.LeftShift].IsPressed ? Gait.Sprint : Gait.Run,
                jump = keys[Key.Space].WasPressed,
            };
            foreach (var chunk in _walkers.Chunks)
                for (int i = 0; i < chunk.Count; ++i)
                {
                    // the template's Walker has controls of its own
                    if (ctx.World.Has<ThirdPerson>(chunk.Entities[i])) continue;
                    Physics.MotorStep(ctx.World, chunk.Entities[i], input, ctx.DeltaTime);
                }
        }

        public void OnDestroy() => _walkers.Dispose();
    }
}
```

`x` and `y` are the stick, from -1 to 1. `yaw` is the camera's yaw in degrees that the stick is relative to. At `yaw` 0, a `y` of 1 moves along the world's `+z` axis and an `x` of 1 along `+x`. A camera behind the character then looks along `+z` and has `+x` on its left, so `Physics.StickX` turns "right on the stick" into the `x` that walks to the right of the picture. The template's camera starts at `yaw` 180 and looks along `-z`, so the example uses 180: `W` walks away from the camera. The motor turns the character towards its movement, and it writes the `Transform` of the object.

The motor draws nothing. A placed model draws itself, and its parts follow the root.

The camera still follows the `Walker`, and `W`, `A`, `S` and `D` move both characters. To follow yours, select `Follow` and pick your object as the `target` of its `CameraRig`. If you no longer need the `Walker`, delete it.

![The Camera Rig block of Follow with Walker in its Target field](pictures/06/camera-rig.png)

> [!NOTE]
> A `FollowCamera` component on a root object makes a third-person camera that trails a target and stays out of walls. The [follow camera](../manual/35-physics.md#follow-camera) section explains its fields.

## Step 5: Play a sound

JAGE plays WAV, FLAC, Ogg Vorbis and MP3 files.

1. Bring a sound file into your project. In the **Project** panel, open the folder it should go into, click **+** and choose **Import Files...**. On macOS and Windows, drag it from the Finder or the Explorer into the **Project** panel, not into the Scene view, and let go over the folder it should go into. On every system, Linux too, you can copy the file into the `assets` folder of your project instead, for example to `assets/audio/hum.ogg`. The editor imports it within a second or two.
2. Select the object that makes the sound, for example `Cube`.
3. Add the component `AudioSource` in the Inspector.
4. Set `clip` with the picker beside the field and choose your file, or drag the file from the Project panel onto the field.
5. Turn `loop` on if the sound repeats. `play_on_awake` is on by default, so the sound starts when the game does.
6. Set `spatial_blend` to `1` for a sound in the world. At `0` the sound is flat, with no position. `min_distance` and `max_distance` set how far the sound carries.
7. Select `Camera`, add the component `AudioListener`, and press Play.

![The Audio Source block of Cube with the fields Clip, Loop, Play On Awake and Spatial Blend](pictures/06/audio-source.png)

The enabled `AudioListener` with the highest `priority` hears. Put it on the camera or on the player.

An `AudioSource` also has `volume`, `pitch`, `mute`, `priority` for the fight over voices, `occludable` to muffle it behind walls, and `reverb_send`.

To give this one sound a filter, an echo, a distortion or a chorus, add the component `AudioSourceEffects` beside it and press **+** at `effects`. The sound runs through the blocks from top to bottom; **Up** and **Down** change the order. See [Effects on one source](../manual/30-audio.md#effects-on-one-source).

To randomise clips, pitch, volume or voice limits across repeated plays, click **+** in the **Project** panel and choose **Sound Group** (or right-click and choose **Create > Sound Group**). The editor writes `<name>.soundgroup.json` in `assets/audio`; double-click it to edit its variations in your code editor.

For a forest, add an `AmbientEmitter` with the ids of your looping wind and one-shot bird groups. Open **Window > Audio** and choose **Hear soundscape**. To hear a character cue, select an object with a `CharacterSoundProfile`, type the cue in **Event name** and choose **Hear event**. Choose **Stop preview** to finish. See [Ambience and characters](../manual/30-audio.md#ambience-and-characters) for distance curves, night sounds and water cues.

## Step 6: Sort sounds into buses

A **bus** is a volume channel with its own fader. Buses form a tree under `master`. Typical buses are `music`, `sfx` and `voice`. A player's volume settings and ducking, where speech lowers the music, work on buses.

The Audio panel is not in the default layout. Open it with **Window > Audio**.

1. The toolbar of the panel shows your audio device, its latency, the voice counts and the CPU share of the mixer.
2. Type `music` in **bus id** and click **Add bus**. Do the same for `sfx`. The panel writes the buses into `assets/audio/main.mixer.json`.
3. Every bus has a level meter, a volume fader, a mute toggle `M`, a solo toggle `S` and a **Remove** button.
4. **Test tone** plays a tone, and **Stop all** stops every sound.
5. In the editor, select the object with the `AudioSource` and type the bus id in `bus`. With an empty `bus`, a sound plays on `master`.

![The Audio panel with Test tone, Stop all, the bus field with Add bus, and the buses master, music and sfx](pictures/06/audio-panel.png)

Your code can change the player's volume of a bus, and the project can define ducking, filters and snapshots. [Buses, ducking and snapshots](../manual/30-audio.md#buses-ducking-and-snapshots) explains each of them.

### Talk to other players

For a co-op session, run `jage audio microphones` to list input devices. Enable the server relay with `NetWorlds.VoiceRelay(server, true)`. Add a `VoiceSpeaker` to each remote player on the client and set its player field to that player's connection ID. Start listening with `VoiceChat.Start(client, false)`. Call `VoiceChat.Frame` each frame with unscaled seconds and your talk button's held state. Let the player choose when to turn on the microphone. The Audio panel shows who is speaking. In a framework game, add a `SpeakingIndicator` to your HUD and call its `Refresh(client)` after each voice frame. See [Voice chat](../manual/30-audio.md) for permissions and player controls.

## Step 7: Know what each machine builds

A build makes a program from your project. The machine you build on decides which platforms you reach.

| Your machine | macOS | Windows | Linux | Android |
|---|---|---|---|---|
| Mac | release and test | test | release and test, not proven | only with a player you build yourself, see step 10 |
| Windows PC | no | release and test | test, not proven | only with a player you build yourself, see step 10 |
| Linux PC | no | test, not proven | release and test | only with a player you build yourself, see step 10 |

"Not proven" means that JAGE makes the build, but nobody has started a game made that way on the other system. Make your Linux builds on Linux.

The reason is the C# of your game. A release build compiles it to native code, and that needs a linker for the system the game is for. Android's comes with Google's tools, and on a Mac the engine brings one for Linux. A test build ships the C# as it is, so it starts slower and is not for players, but you see your game on the other system without owning a second computer to build on.

For Windows from a Mac, or for Linux, you need that system's player once. It is not in the JAGE zip and does not lie beside it. It comes from a JAGE feed, whose operator gives you a `.jageaccess` file. Without a feed, build on the system the game is for. With one, run these two lines, for Linux with `linux` in place of `windows`:

```text
jage export feeds add my-feed --access-file <file>
jage export install windows --from my-feed
```

Then pick the system in the **Build** panel; **Test build** is on by itself where your machine makes no release build. Or use a terminal:

```sh
jage build . --platform windows --development --coreclr --out builds/windows-test
```

A build writes into the folder `builds/<platform>` of your project.

The name and the version of your app come from `settings.player` in `project.json`. The template sets `product_name` and `version`. A project can add `icon`, `company_name`, `bundle_identifier`, `category`, `copyright` and more. The app carries them on macOS, Windows and Linux.

## Step 8: Build and run for macOS

1. In the editor, press `Cmd+B` (**File > Build And Run**) to build and start `<Name>.app` on your Mac, or open the **Build** panel (**Window > Build**) and click **Build** or **Build & Run**.
2. The build runs in the background so the editor stays responsive. The **Build** panel shows live progress with a **Cancel** button and streams output to the **Console**.
3. When it finishes, click **Show in Finder** in the **Build** panel (or open `builds/macos` in your project folder). It holds `<Name>.app`.

![The Build panel with the platform, the check boxes Test build and Release build and the buttons Build and Build & Run](pictures/06/build-panel.png)

Or use a terminal in the project folder (add `--launch` to start the built app).

```sh
jage build . --platform macos --out builds/macos --launch
```

Point `--out` at a folder of its own: the build removes the files in it that it did not write, and it refuses a folder that holds other files, so nothing of yours goes.

The app holds your content in packs, your C# as native code, the shaders for the Mac's graphics chip, and a signed manifest. The build signs the app ad hoc.

A build that other people get takes one more word: add `--release`, or turn on **Release build** in the Build panel. The first one makes a key for your game and says in which file it lies. Copy that file to a safe place and give it to nobody: a game you gave out takes updates from no other key. [Make a build to give out](../manual/39-first-game.md#make-a-build-to-give-out) has the details.

If the build stops, it says why. `jage doctor --platform macos` lists what the Mac needs, each with its fix. A finished game needs one free download on each system; [your first game](01-quickstart.md#get-the-tools-for-a-build) names it. A test build needs none: turn on **Test build** in the Build panel, or add `--development --coreclr` to the command.

The ad hoc app starts on your Mac. A Mac that downloads it starts it only when it carries a Developer ID signature and Apple's notarisation. Build it with `--sign-identity dry-run`, then seal it on the Mac that holds your Developer ID certificate:

```sh
jage build . --platform macos --out builds/macos --sign-identity dry-run
jage seal builds/macos --sign-identity "Developer ID Application" --notarize --notary-profile <keychain item>
```

The keychain item is the one `xcrun notarytool store-credentials` made; pass `--notary-keychain <keychain file>` (or set `JAGE_NOTARY_KEYCHAIN`) when it lives in a dedicated keychain. See [Developer ID and notarisation](../manual/28-build.md#developer-id-and-notarisation) for the steps.

### Check what a returning player downloads

Try `jage play . --load-detail coarse` to see a complete view while distant models gain detail. Compare it with `jage play . --load-detail whole` at the same starting camera. See [Load under a cover](../manual/26-player.md#load-under-a-cover).

Run `jage play . --record-loads loads.json` if code picks assets by name. To include that list and keep the block order when you release an update, follow [Keep a download small](../manual/28-build.md#keep-a-download-small). Compare the download with and without `--reblock` on a build that uses `--base`.

## Step 9: Build and run for Windows

Build on a Windows PC with the C++ tools of Visual Studio, which link your game; [your first game](01-quickstart.md#get-the-tools-for-a-build) names the download.

1. In the editor, press `Ctrl+B` (**File > Build And Run**) to build and start `<Name>.exe` on your PC, or open the **Build** panel (**Window > Build**) and click **Build** or **Build & Run**.
2. The build runs in the background with live progress, a **Cancel** button, and a **Show in Explorer** button when finished pointing to `builds\windows`.

Or use a terminal (add `--launch` to start the built player).

```sh
jage build . --platform windows --out builds/windows --launch
```

The folder holds your game as `<Name>.exe`, with its icon and version, your game's code in the folder `game`, your packs and a manifest. Copy the whole folder to another PC to run the game. It needs no extra runtime; [Windows: what a build ships](../manual/28-build.md#windows-what-a-build-ships) says which PCs it runs on. The game is not signed, so Windows may warn when somebody downloads it (SmartScreen). The player opens no console window. Its diagnostics go to `player.log` in the game's data folder, `%APPDATA%\<product name>\client\` (a dedicated server writes `server\`, a second copy of the game running at the same time `client-2\`).

## Step 10: Build and run on an Android phone

Android needs Google's tools, the JAGE player for Android and a phone. If you do not want to make games for phones, go on with step 11.

1. Install Google's tools with the first line below. The first time it stops and names the licence of these tools. Read it with `jage engine module licence android`, then run the install again with the option that the message shows.
2. Load the JAGE player for Android with the second line: one file for current phones and one for older ones. If you leave it out, the first build loads them.
3. On your phone, turn on USB debugging in the developer options, connect it with a cable, and allow the computer when the phone asks.

```sh
jage engine module install android
jage export install android
```

On a Linux PC the first line needs OpenSSL 3, which almost every desktop has. If it is missing, or if you want to fetch the files with a browser, see [Downloads on Linux](../manual/28-build.md#downloads-on-linux).

Now build from the editor.

1. Open the **Build** panel (**Window > Build**), choose **android** in the platform menu and click **Build & Run** (after building once for Android, `Cmd+B` / `Ctrl+B` remembers Android for this project).
2. The first time you send a game to a phone, the editor asks whether to install on it, by the phone's name. Click **Yes** (on Windows **OK**). It does not ask again for that phone.
3. The command builds the project into `builds/android`, installs it on your phone and starts it. It runs as an operation, so the editor keeps working. The Console shows the lines of the build and the lines of the app.
4. If the Android tools are missing, the Console says what is missing.

The Build panel shows the same settings: a platform menu, a device menu and the button **Build & Run**. If the panel shows **Read devices**, click it to see your phones. With more than one phone connected, choose the device there, because the command does not guess. The panel is not in the default layout. **File > Build** and **Window > Build** open it, and the editor's tour opens it at step six.

The terminal does the same.

```sh
jage build . --platform android --out builds/android --install --launch
```

The first time, the command stops, names the phone it found and prints the same command with `--device` and the phone's serial. Run that line once. After that the short command works for this phone.

The APK holds the 64-bit and the 32-bit ARM version of your game. JAGE signs it with a test key. It installs on your own devices; a store does not take it. A build for a store takes `--release` and an upload key of your own; [Android](../manual/28-build.md#android) has the steps.

> [!WARNING]
> The first build of each platform is the slowest, because it compiles your game and the shaders from scratch. The first test build of a new project takes about one minute on a Mac and one to two minutes on a small Windows PC, longer when you have changed shaders or materials. The builds after it reuse what did not change.

## Step 11: Preview an itch.io release

For a game at `studio.itch.io/sample`, preview the Windows build from step 9 in your project folder. Replace `studio/sample` with your own account and game.

```sh
jage publish itch --target studio/sample --channel windows --version 1.0.0 --dry-run
```

Make the build that you publish with `--release` (step 8). The command checks it against the key inside its player and needs no key from you.

Look for `builds/windows`, `studio/sample:windows` and version `1.0.0` in the preview. It verifies the signed build without uploading anything. Add `--channel mac` to require the macOS build as well. If either build fails verification, rebuild it and preview again.

> [!WARNING]
> Only publish when the game owner has asked for this release. Have your secret manager set `BUTLER_API_KEY` in the environment, then remove `--dry-run` to upload. Check the build ID for each channel on itch.io.

[Publishing to itch.io](../manual/28-build.md#publishing-to-itchio) walks through the first upload.

## Step 12: Run a C++ game in the browser

Use a web runtime linked with your C++ game. The build host also needs a copy of that module built for the host, so that it can play the scenes and collect their shaders. For a Mac with the matching web export package installed, replace the path to the host module with yours.

```sh
jage build . --platform web --development --census-module ./libGame.dylib --out builds/web
jage web serve builds/web
```

Open the URL printed in the terminal. Click **Fullscreen** to fill the screen. Escape returns to the page. Stop the local server with Ctrl+C.

Publish the whole folder on one HTTPS origin. Give the page and files the two response headers listed in `hosting.txt`. The browser needs them to share memory across the game's threads. See [Web](../manual/28-build.md#web) to build the runtime or embed the game inside your own page.

## Bake a data file

Follow [Bake steps in C#](../manual/28-build.md#bake-steps-in-c) to count the bytes in a text file and ship the answer. Choose **Window > Build > Verify bake steps** before clicking **Build**. Change the text and build again. Look for the changed count in `baked/counts.bin` beside the built game's other data. A build server needs `--trust-extensions` for that project. Add `--verify-bake` to check the output twice.

## Check a world with missing ground

If you see the persistent objects but the ground is missing, check the Console for a warning that names the scene and its chunks. In a game with scripts, check again after you stop Play.

For a world named `valley`, run `jage play . --scene valley --stream valley --frame-summary`. Read the streamed world line after you quit. It shows how many chunks are active and loaded, how many terrain tiles arrived and how many tiles or assets failed. To stream the same world on each launch, set `streaming.client.world` to `valley` in the project settings. See [Streaming](../manual/41-streaming.md).

## Check performance in the player

1. Aim the Scene view at a busy part of the level. Choose **Entity > Create > Hardware Station**.
2. Move to another view and repeat. In the Inspector, set each station's hold time. Save the scene.
3. In the standalone player, press F8 and choose **Hardware test**. The camera visits each station at every available quality tier. The player saves its recommendation for the next launch. A quality tier picked in the game's settings still wins.
4. To run the same flight from the project directory and inspect the timings, use `jage play . --hardware-test --json`.

Reports stay on the device unless you choose to send one to the project's configured endpoint. Set `hardware_test_target_fps` under `settings.player` in `project.json` to a number from 1 to 1000 (default 60). The first start aims for the same rate. Set `auto_tier` there to `false` to leave the choice to the player. Your options screen can read [the first start's result](../manual/26-player.md) with `Quality.FirstStart`.

## Where to go next

- [Write gameplay in C#](03-csharp-scripting.md) covers the systems that drive bodies and sounds.
- [Lighting, materials and post-processing](05-lighting-materials.md) lights the world you made solid.
- [Build visual effects with VFX Graph](07-vfx-graph.md) adds fire, smoke and water-jet particle effects.
- [Bodies and colliders](../manual/35-physics.md#bodies-and-colliders) explains the fields that matter most.
- [Character motor](../manual/35-physics.md#character-motor) lists its values.
- [Audio](../manual/30-audio.md) covers buses, parameters and streaming.
- [Hosts and targets](../manual/28-build.md#hosts-and-targets) explains which machine builds which platform.
- [Android](../manual/28-build.md#android) takes an app from the tools to the package.
- [Windows: what a build ships](../manual/28-build.md#windows-what-a-build-ships) says what players need.
- [Give a Windows game to others](../manual/28-build.md#give-a-windows-game-to-others) says what your players have to agree to, with a sentence to copy.
