---
title: Make a 2D game
summary: Create a 2D project, paint a tiled room with collision, light it with a 2D light and shadow, add a character and pickup with sound, and build an app.
category: user-guide
level: beginner
minutes: 15
---

# Make a 2D game

Build a small playable 2D room starting from the **2D platformer** template. You will paint solid floors, slopes and seamless ledges on a tile layer, adjust 2D lighting and a shadow outline, inspect a character with a following pixel camera, add a gem pickup with sound, run the game's test and build an app.

The steps below work in the editor. Terminal equivalents assume `jage` is on your `PATH`; see [put jage on your PATH](01-quickstart.md#put-jage-on-your-path).

## Step 1: Create a new 2D project

1. Open the JAGE editor, select the **2D platformer** card in the start view, type `LanternRun` in **Name**, and click **Create project**.
2. Or create it from a terminal and open it:

```sh
jage new LanternRun --template 2d
cd LanternRun
```

The project sets `settings.view` to `"2d"`, so the Scene view opens flat on the XY plane with **Rect Tool** (`T`) active, **2D** turned on in the Scene toolbar, and **Entity > Create** listing the **2D** submenu first. Click **Play** (or press **Cmd+P** / **Ctrl+P**) to try the starter room right away: move with **A** and **D** (or the arrow keys / left stick) and jump with **Space** to climb the ramp, land on the mossy ledge and collect all five gems. Click **Stop** (**Cmd+Shift+P** / **Ctrl+Shift+P**) when you are ready to build onto the room.

## Step 2: Paint your own room

Open **Window > Tile Palette**. The palette loads `assets/tilesets/level.tileset.json` and lists the scene's three **Tile Layer 2D** entities under **Layers**: **Tiles** (solid ground, walls, mossy ledges and 45-degree ramps), **Decor** (pillars, capitals, grass tufts and the hanging lantern) and **Background** (recessed stone backwall).

1. Select **Tiles** in the **Layers** list so your strokes land on the colliding layer. Click **Dim Others** if you want **Decor** and **Background** dimmed while you paint.
2. Pick **turf** (tile 1) or **brick** (tile 3), press **B** for **Brush** (or **U** for **Rectangle**, **L** for **Line**, **G** for **Fill**, **D** for **Eraser**, **I** for **Picker**), and paint a new alcove or platform inside the room.
3. Pick **ramp** (tile 5) and click **Mirror across** (**Shift+[**) to flip it horizontally so it climbs from left to right. Watch the live preview in the Scene view before you click to paint.
4. Click **Mossy Ledge** under **Stamps** (or drag across **ledge_left**, **ledge** and **ledge_right** in the sheet) to stamp a seamless three-cell half-top ledge in one click. Every stroke is one undo step (**Edit > Undo**, **Cmd+Z** / **Ctrl+Z**).
5. To add your own art, drop a PNG sprite sheet into `assets/sprites/`, slice it into grid cells (`sprite.slice`), then drop the sheet onto **Tile Palette** to create a new `.tileset.json` asset (`tile.set.new`).

For a single picture, drag it from the Project panel onto the **Sprite** field of a **Sprite Renderer**. If the picture came in as an ordinary texture, the editor imports it as a sprite and tells you in the Console. One undo takes back both changes.

From a terminal, the same paint stroke uses `tile.paint` or `tile.rect` (cell `(0, 0)` starts at the layer's **Origin**, `X -8`, `Y -4` in the starter room):

```sh
jage edit tile.rect --project . --scene main layer=Tiles x0=2 y0=5 x1=4 y1=5 tile=4
```

Every painted cell on **Tiles** updates both the sprites and the merged 2D physics colliders automatically, with no extra collider boxes to place by hand.

## Step 3: Place props and light the room

The template lights the room with two **Light 2D** entities and one **Occluder 2D**: **LanternLight** (a warm `Point` light casting a soft 2D shadow below the floating mossy ledge via **ShadowEdge**) and **AmbientLight** (a soft `Directional` fill light with **Shadows** off so bricks inside the shadow stay readable).

1. Select **LanternLight** in the **Hierarchy**. In the **Scene** view, drag the outer circle handle to widen or tighten **Range**, or adjust **Intensity**, **Height**, **Softness** and **Color** under **Light 2D** in the **Inspector**.
2. Select **AmbientLight** to adjust the shadow fill brightness with **Intensity** and **Color**, or select **ShadowEdge** and drag its **A** and **B** endpoint handles (under **Occluder 2D**) to line up the shadow edge with any new platform you painted.
3. To add another light or shadow edge, choose **Entity > Create > 2D > 2D Point Light** or **Entity > Create > 2D > Shadow Outline**, or add a sprite by dragging any PNG from the **Project** panel straight into the 2D **Scene** view.
4. Click **Px**, **Cell** or **Edges** in the Scene toolbar (`view.snap`) to snap drags cleanly to artwork pixels, tile cells or nearby sprite edges, and click **Game Pixels** (`view.game_pixels`) to preview the exact pixel-snapped frame of your **Camera 2D**.

## Step 4: Character and following camera

Select **Hero** in the **Hierarchy** to inspect how JAGE's 2D character is wired in the **Inspector** without custom collision code:

- **Character Motor** moves the character by swept capsule checks against the tile colliders (**Run Speed**, **Jump Height**, **Gravity**, **Max Slope** 50 degrees for the 45-degree ramps, and **Drawn On Ground** so the hero's feet stand flush on the floor).
- **Body 2D** constrains the motor to the XY plane and keeps its **Transform** rotation untouched so the child **HeroSprite** flips cleanly with **Flip X** on **Sprite Renderer**.
- **Tile Focus 2D** tells every **Tile Layer 2D** to keep chunks resident around the hero as the level grows.
- **Audio Source** holds `assets/audio/pickup.wav` in **Clip** (**Play On Awake** off, **Spatial Blend** 0 for 2D audio).

Select **Camera** to inspect **Camera 2D**:

- **Reference Width** 320 and **Reference Height** 180 at **Pixels Per Unit** 32 scale cleanly by 4x on a 1280 x 720 window with **Integer Scale** and **Pixel Snap** on.
- **Target** points at **Hero**, with **Offset**, dead-zone **Margins** and smoothing **Half Life** handled by the engine's built-in 2D camera follow system. Drag the camera frame, offset cross and dead-zone handles directly in the **Scene** view.

In `source/Game.cs`, `MoveSystem` reads the `Move` and `Jump` actions from `assets/input/controls.actions.json` and steps the motor with one engine call:

```csharp
MotorInput input = new MotorInput
{
    x = Math.Clamp(moveInput, -1f, 1f),
    gait = Gait.Run,
    jump = jumpPressed,
};
Physics.MotorStep(ctx.World, chunk.Entities[i], in input, ctx.DeltaTime);
```

## Step 5: Pickups, sound, HUD and win

Select **Pickup1** in the **Hierarchy**, choose **Edit > Duplicate** (**Cmd+D** / **Ctrl+D**), and move the copy onto a platform you painted in Step 2.

- Each gem holds a **Sprite Renderer** and the **Pickup** component (**Radius** 0.55).
- `PickupSystem` in `source/Game.cs` checks overlap with `PlatformerRules.OverlapsPickup`, hides the collected gem's sprite, plays the chime with `AudioSources.Play(_world, heroEntity)`, and sets `Hero.won` once every `Pickup` in the scene is collected.
- `HudSystem` reads the count from `Hero` and updates the `count` and `win` labels in `assets/ui/hud.xml`, styled by `assets/ui/hud.uss`.

Click **Play** and collect every gem in your modified room. Listen for the pickup chime on each gem and watch the counter reach the total and show **YOU WIN**.

## Step 6: Test and build the app

Run the project's tests and a headless play check from the project folder:

```sh
jage script test --project .
jage play . --offscreen --frames 180 --fixed-hz 60 --input tests/play.input.json --fail-on warning --json
```

`PlatformerTests.cs` loads the `main` scene, replays the recorded keys from `tests/play.input.json`, verifies all five gems, five chime plays, camera follow and win state, and checks that the world hash is non-zero. If you reshaped the room so the original path changes, update `tests/play.input.json` to match your new route.

When the tests pass, build a standalone app for your machine:

```sh
jage build . --platform macos --out builds/macos
```

Replace `macos` with `windows` or `linux` on those systems, or add `--development --coreclr` for a quick test build without installing platform build tools. See [Get the tools for a build](01-quickstart.md#get-the-tools-for-a-build), [Working in 2D](../manual/14-editor.md#working-in-2d), [Give a sprite your own picture](../manual/46-sprites.md#give-a-sprite-your-own-picture) and [Build the app](../manual/39-first-game.md#build-the-app) for the full reference.
