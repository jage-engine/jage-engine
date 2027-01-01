---
title: Lighting, materials and post-processing
summary: Set up lights and exposure, give the world a sky with a time of day, edit materials, build a shader graph and grade the final image.
category: user-guide
level: intermediate
minutes: 40
---

# Lighting, materials and post-processing

JAGE lights a scene with real units. A sun is measured in lux, a lamp in lumen or candela, and the camera has an exposure like a real camera. When you know that one rule, the settings behave as you expect.

This guide uses the project from [Your first 3D game](01-quickstart.md). You change lights and exposure, add a day-night sky, edit a material, build a shader graph and grade the image with a volume. You can follow every step in the editor. Step 6 also gives a terminal command. The note at the end of [step 10 of the first guide](01-quickstart.md#put-jage-on-your-path) shows how to put `jage` on your PATH.

## Step 1: Learn the units and the exposure

The template's camera is exposed for a sunny day. Its `Camera` component has `exposure_mode` set to `Fixed` and `ev100` set to `15`. Everything else follows from that.

| Light | Unit | Value in the template |
|---|---|---|
| Directional light (the sun) | lux | `Sun` has `intensity` 100000 |
| Point light and spot light | lumen or candela, chosen by `unit` | a `Light` component you add has 800 lumen, a 60 watt bulb |

At `ev100` 15 a surface in full sun is white. A lamp of 800 lumen is lost next to it. Three ways lead to a lamp you can see.

- Make the lamp very bright. In daylight a lamp needs values like 500000 candela.
- Lower `ev100` on the camera. A lower value makes the image brighter. Each step of 1 doubles the brightness.
- Set `exposure_mode` to `Auto`. The camera then meters the frame, as a real camera does, and opens up in the dark.

`Physical` is the third mode. It takes `aperture`, `shutter` and `iso` from a real camera. `exposure_compensation` adds or removes stops in every mode.

### See your light in the Scene view

Three buttons above the Scene view decide what it draws while you work. They never change the scene or the game.

- **Scene light** shows the scene under its own lights. Click it for **Neutral light**, a working light that shows a shape or a material whatever the scene is lit by. `view.light` with `turn` and `height` in degrees moves it.
- **Effects** turns clouds, fog, rain, post-processing, particles and moving plants and water on or off together. The arrow beside it lists each with a check box. A new project starts with the sky alone.
- **Fixed brightness** holds the picture still while you work. Click it for **Game brightness**, which follows a camera in `Auto` as the game does.

The same switches are **View > Neutral Light**, **View > Effects** and **View > Fixed Brightness**. The **Game** tab always shows the finished picture.

### Compare daylight settings

Open **File > Project Settings > Rendering** beside the **Game** view. Choose the **Quality tier** you want to see. In **Edit**, choose that tier to change it alone. Choose **Project** to give all tiers a shared value. The line under each control shows which tiers have a different value.

1. Find a shaded wall beside sunlit ground. On the scene's **Environment**, turn on `dynamic_gi`. Under **Light**, set **Bounced light** to **Fine (per pixel)**. Use **Turn on required settings** if the light grid is off. Watch for colour reflected from the ground onto the wall.
2. Try **Bounced light detail** on **Medium**. Look where the wall meets the ground. If **Ambient occlusion** needs a feature, click **Add AmbientOcclusion**.
3. Under **Shadows**, set **Contact shadows** to **Medium**. Adjust **Contact shadow length** in metres until small objects look grounded. Reduce **Contact shadow thickness** if a dark rim appears.
4. Under **Edges**, compare **FXAA** and **Temporal** while moving past a railing. If you use an upscaler, **Sharpness and scale** shows which one runs and why the camera might have chosen another.

Use **Back to default** to remove a single override. If the running game chooses another value, the row shows what it uses.

## Step 2: Edit the sun

1. Select `Sun` in the **Hierarchy**.
2. In the `Light` block of the Inspector, look at these values.

| Field | What it does |
|---|---|
| `kind` | `Directional`, `Point` or `Spot`. |
| `color` | The colour of the light. |
| `color_temperature` | A kelvin value the colour is multiplied by. `0` means none. |
| `intensity` | Lux for a directional light. |
| `shadows` | Turns the shadows of this light on or off. |
| `soft_shadows` | Soft edges. Off gives hard edges. |
| `shadow_strength` | How dark the shadow is, from 0 to 1. |

3. A directional light shines along its own rotation. Change the second `rotation` value in the `Transform` block, or press `E` in the Scene view and turn the light with the rings. The shadow of the cube moves with it.

The position of a directional light does not matter. Only its rotation does.

### Close a room to direct sun

1. Fit an `OcclusionCell` to each room. Keep every renderer in one box. Give every door, window
   and other opening an `OcclusionPortal`. Include windows behind the camera.
2. Keep **Sunlight passes** checked. Clear it only where a permanent bend blocks direct sunlight
   throughout the day. The camera can still see through the opening.
3. Move the door leaf and change `open` together. In C# use
   `world.Get<OcclusionPortal>(door).open = true`. If a wall can break, add a portal for the new opening.
4. Run `jage occlusion check` with a camera flight. Use `--sun-arc 5 65 70 290` to check elevations
   from 5 to 65 degrees and headings from 70 to 290 degrees, or omit the option to test the scene sun.
   Inspect any point it reports. If in doubt, keep the opening lit.

A camera that sees only sealed rooms skips direct sunlight and its shadows. A view through to
a lit room keeps both. Sky light, bounce and local lamps still light the room.

## Step 3: Add a point light or a spot light

1. Click **+** in the Hierarchy and pick **Point Light** or **Spot Light**. The light stands where the Scene view looks.
2. Name it `Lamp` in the Inspector and press `Enter`. Set `position` in its `Transform`, for example `2`, `2`, `2`.
3. For a spot light, set `spot_angle`, the width of the cone in degrees, and `spot_blend`, the softness of its edge from 0 to 1. It points down at first. Aim it with the rotation of the `Transform`.
4. Set `range` to the distance in metres where the light fades out.
5. Change `intensity` until the light looks right. A new light starts at a value that shows at your scene's exposure: 500000 candela with the template's daylight, far less in a night scene.

Shadows of a point or spot light cost time. Turn `shadows` off on a small light that does not need them.

> [!TIP]
> Each selected light draws as a marker in the Scene view. Select the marker or the row in the Hierarchy and the Inspector shows the light.

### Turn a lamp off while the game runs

Write `world.Get<Light>(lamp).intensity = 0` in a system and the lamp is out in the same frame. In a scene with `dynamic_gi` on in its `Environment`, the light that walls and floors pass on follows by itself within about a second.

A room behind an open door, where the lamp's light arrived only round the corner, takes longer. Name it once in the moment of the change, by its centre and its size, and it goes first:

```csharp
Application.RefreshLighting(new Bounds(new Vec3(4, 1.5f, 0), new Vec3(5, 3, 6)));
```

To try the same in the editor, choose **Tools > Refresh Lighting**.

## Step 4: Give the world a sky and a time of day

The template already has a sky. The `Environment` in `scenes/main/scene.json` uses the material `JAGE/PhysicalSky`, which draws a physical sky from the position of the sun. You add a `Sky` component when the sun should move through a day, or when you want the clouds and the mist of a `Weather`.

1. Press `Cmd+K` or `Ctrl+K` to open the Command Palette.
2. Type `Set Sky` and press `Enter`. The command creates an object with a `Sky` component and lets it aim the first directional light of the scene, which is `Sun`.
3. Select the new object and edit its `Sky` block.

| Field | What it does |
|---|---|
| `time_of_day` | The hour at the start, from 0 to 24. |
| `day_length_minutes` | Real minutes for a whole day. `0` holds the hour you set. |
| `sun_by_location` | **Real Place** places the sun by date and latitude. Leave it off for a free arc. |
| `latitude`, `day_of_year` | Degrees north (negative south) and day 1 to 365. The date repeats at midnight. |
| `north_degrees`, `mirror_east` | North turns from -Z towards +X. Use **East is Left** for a mirrored scene. |
| `sun_azimuth` | Turns the free arc about the up axis, in degrees. |
| `sun_peak_elevation` | The sun's height at noon, in degrees. A low value suits a place far from the equator. |
| `turbidity` | Haze. A higher value gives more haze. |
| `night_sky` | Stars, the Milky Way and the glow of the night sky. |
| `moon_disc_white` | How bright the brightest point of the moon may be, compared with white on screen. `0.5` shows its dark seas at night, at every phase. `0` leaves the real brightness. |
| `moon_sky` | How much of the moonlight the sky scatters, from `0` to `1`. A lower value darkens the sky around the moon. The light on the ground stays. |

In the running game, a `Sky` sets the direction, colour and brightness of the light it aims. That light's own rotation then no longer decides where the sun is. Change `time_of_day` and, on the free arc, `sun_azimuth`.

Try **Real Place** at latitude 47.3 on day 172. Set the time to 12 and north to 0. The sun stands in the south, towards +Z. Select the Sky to check the compass. The Inspector shows sunrise and sunset in solar time.

Press Play to see a day pass when you set `day_length_minutes` to a small number such as `2`.

> [!WARNING]
> At `Fixed` exposure with `ev100` 15 a night is black, just as with a real camera set for the sun. Set `exposure_mode` of the camera to `Auto`, and the camera opens up to the stars. The Scene view shows it under **Game brightness**.

Click the active scene name above the objects in the **Hierarchy**. The **Inspector** now shows **Environment** and the scene name. Under **Fog**, turn on **Fog** and use **Exponential** or **ExponentialSquared** to adjust the density, or **Linear** to set start and end distances. Check **Fog** in the list beside **Effects** and watch the Scene view as you change the values. Save the scene to keep them.

For ambient light, choose **Skybox** to adjust the sky intensity, **Trilight** to set three colours or **Flat** to set one colour. Under **Reflections**, choose **Custom** to pick a cube sky material. Hover a label for its field name.

| Field | What it does |
|---|---|
| `ambient_intensity` | Multiplies the ambient light from the sky, from 0 to 8. The template uses `4`. |
| `fog` | `true` turns fog on. |
| `fog_density`, `fog_color` | How thick the fog is and its colour. |
| `reflection_intensity` | How strong the sky reflects in shiny surfaces. |

A `Weather` in the scene brings its own haze in place of this fog. Set its `fog_source` to `Environment` to keep the fog you set here and let it rain in it.

## Step 5: Edit a material

A material says how a surface reacts to light. The template keeps its materials in `assets/materials`: `ground`, `grass` and `cube` for the scene, the folder `figure` with the skin, the hair and the clothes of the figure, and `default-sky` for the sky.

1. In the **Project** panel, click `ground.material.json`.
2. The **Inspector** shows the material: its texture slots (Base Map, Bump Map and the others) and below them `Material Lit` with its properties. Change Smoothness and Base Color, or pick a texture for Base Map with the `...` button.
3. Every change writes the file at once and is one step of **Undo**, and the Scene view shows the result.

To put a picture of your own on a surface, bring its file into the project first. There are three ways.

- In the **Project** panel, open the folder the file should go into, click **+** and choose **Import Files...**. You can also right-click in the panel. Several files can be chosen at once.
- On macOS and Windows, drag the file from the Finder or the Explorer into the **Project** panel and let go over the folder it should go into.
- On every system, Linux too, copy the file into the `assets` folder of your project, for example to `assets/textures/wood.png`. It shows up in the **Project** panel within a second or two.

PNG, JPEG, TGA, TIFF, BMP, HDR and EXR files work. Then click your material and pick the picture for Base Map with the `...` button.

### Bring in the maps of a painting program

A painting program writes several pictures for one surface: colour, normal, roughness, metallic, occlusion, height. You do not have to pick them one by one.

1. In the **Project** panel, open the folder the pictures should go into.
2. Select all pictures of the set in the Finder or the Explorer and drag them onto the object in the **Scene** view. On every system you can choose **Tools > Bring In Texture Set** instead and then drag the new `.material.json` onto the object.
3. JAGE reads from the names what each picture holds, makes one material and puts it on the object. Several sets at once go on the parts of the model whose materials have their names.

When two pictures claim to be the same map, or nothing says which way the green of a normal map points, JAGE asks. The second answer counts for the whole project. `Cmd+Z` or `Ctrl+Z` takes all of it back.

Click the new `.textureset.json` in the **Project** panel to see or change what each picture is used for. The names JAGE understands are in the manual, chapter 10, "Names of maps".

The most useful properties of a material are these.

| Property | What it does |
|---|---|
| `_BaseColor` | The colour and the alpha, with linear values from 0 to 1. |
| `_Metallic` | 0 for plastic or stone, 1 for metal. |
| `_Smoothness` | 0 is rough and 1 is a mirror. New materials start matte at 0.15. |
| `_EmissionColor` | Light the surface gives off. It can exceed 1. Values around 10 make bloom glow. |

> [!TIP]
> A transparent `Lit` material keeps its highlight and its reflection of the sky even where its alpha is 0. That is right for glass. On a card of mist, smoke or leaves it shows the whole rectangle with hard edges. Set `_BlendModePreserveSpecular` to `0` in the material, or `"preserve_specular": false` in the `target` of its shader graph, and the card fades out with its alpha.

The `shader` of a material picks the family. `Lit` is the standard physical shader. `SimpleLit` is a cheaper highlight, `Unlit` ignores light, `Toon` quantises the light into steps with an outline, `Flat` shades each face flat, and `ShaderGraph` runs a graph you built (Step 6).

The API reference page `materials` lists every texture slot of every shader: what it holds, what each channel means and what counts without a texture. When a value has no effect, check its name. A name the shader does not know shows as a warning under the shader in the Inspector, with the closest known name, and `jage assets scan` prints the same line.

To use a material, select an object and pick the file in the Inspector, or drag the file from the Project panel onto the field. The field lights up when the asset fits and turns red with the reason when it does not. With several objects selected the drop sets all of them, and `Cmd+Z` or `Ctrl+Z` takes it back in one step.

- An object with a mesh has a `MeshRenderer` block. Pick the material in its `material` field, or fill the `materials` list for a mesh with several parts.
- A greybox shape such as the template's `Cube` has a `CsgCombine` block. Its `materials` list holds the material. A picture on the shape repeats every metre. `scale` under `uv` sets another size.

You can also drag the material from the Project panel onto a mesh or a shape in the Scene view (a box shows which object gets it), onto the object in the Hierarchy, or onto the `material` field.

To make a new material, click **+** in the **Project** panel and choose **Material** (or right-click and choose **Create > Material**), type its name and click **Create**. The new `.material.json` opens directly in the Inspector with matte Lit defaults (`_Smoothness` `0.15`). You can also duplicate an existing material with right-click > **Duplicate** and rename it with `F2`.

## Step 6: Build a shader graph

A shader graph is a node network that makes a material. The editor has a panel for it, but the panel is not in the default layout. Open it with **Window > Shader Graph**.

1. Click **New Graph**. The panel writes `assets/shaders/Graph1.shadergraph.json` with the stack of the Lit shader.
2. Open the **Add Node...** list and pick a node. The new node appears at the top left of the canvas.
3. Drag a node by its title to move it. Drag the background to pan.
4. To connect two nodes, click an output port of one node, then an input port of another. The editor checks the types and refuses a loop.
5. Click a node to edit its settings and unconnected inputs below the canvas. **Disconnect** removes the edge into an input, and **Remove** removes the node.
6. Use **Undo** and **Redo** for your edits.
7. Click **Generate**. The status line shows the hash of the generated shader, or the first error.

8. Click **New Material** and enter `materials/Glow` in the path field after **Assets/**. Click **Create**. The editor adds `.material.json` and opens the new material in the Inspector with the graph's default values. If the file exists, enter a different name.

The equivalent terminal command from your project folder is

```sh
jage edit shadergraph.material --project . path=shaders/Graph1.shadergraph.json out=materials/Glow.material.json create_only=true
```

Then assign `Glow.material.json` to an object as in Step 5. Select the material in the Project panel to edit the properties of the graph.

## Step 7: Grade the image with a volume

A **volume** changes the look of the final image: tonemapping, bloom, vignette, colour grading, depth of field, motion blur and more. The template has one global volume on the `PostProcessing` object. It needs `post_processing` turned on in the `Camera`, and the template does that. In the Scene view it shows with **Post-Processing** checked in the list beside **Effects**.

1. Select `PostProcessing`. The `Volume` block has these fields.

| Field | What it does |
|---|---|
| `global` | `true` applies everywhere. `false` applies inside a box. |
| `weight` | How much of the profile applies, from 0 to 1. |
| `priority` | A higher value wins over a lower one. |
| `extents` | The half size of the box of a local volume. |
| `blend_distance` | The distance in metres over which a local volume fades in. |
| `profile` | The profile file with the effects. |

2. The profile is a file in `assets/volumes`. The template's `default.volume.json` sets Neutral tonemapping and a mild bloom.
3. To edit the profile's effects, click `default.volume.json` in the **Project** panel, or expand the **Volume Profile** card below `Volume` on `PostProcessing` in the **Inspector**.
4. Open **Add Override...** and choose **Vignette**. Turn on the override checkbox next to **Intensity** and **Smoothness** (or drag their sliders directly) and set `Intensity` to `0.75` and `Smoothness` to `0.7`. **Intensity** is the share of light the farthest corner loses, and at `1` that corner takes the vignette's colour completely. **Smoothness** sets how far the shade reaches inwards: at `0` it stays in the corners, at `1` half of it already lies half the way to the corner. Every change writes the `.volume.json` file as one step of **Undo** and updates the Scene and Game views live.
5. In the **Tonemapping** card, switch **Mode** between `None`, `Neutral`, `ACES`, `Filmic` and `AgX`. Use **All**, **None** and **Remove** on each effect card to toggle or remove overrides.
6. For a local mood, click **+** in the **Project** panel and choose **Volume Profile** (or right-click and choose **Create > Volume Profile**), type `dusk` and click **Create** (or duplicate `default.volume.json`). Edit `dusk.volume.json` in the **Inspector**, assign it to a second object with `Transform` and `Volume`, set `global` to `false`, give it `extents` and a `blend_distance`, and put the camera inside the box. The effects blend by weight and priority.

> [!NOTE]
> The Console warns when a profile is not bound, and then the volume applies nothing.

A profile made with an earlier version of the engine used another scale for the vignette, and the same numbers now give a lighter shade. This table gives the nearest new values as **Intensity / Smoothness**.

| Old Intensity | old Smoothness 0.2 | 0.4 | 0.6 | 1 |
|---|---|---|---|---|
| 0.1 | 0.05 / 0.4 | 0.1 / 0.35 | 0.1 / 0.7 | 0.2 / 0.5 |
| 0.15 | 0.1 / 0.45 | 0.2 / 0.45 | 0.25 / 0.6 | 0.4 / 0.6 |
| 0.2 | 0.15 / 0.6 | 0.3 / 0.6 | 0.4 / 0.65 | 0.6 / 0.7 |
| 0.25 | 0.25 / 0.55 | 0.45 / 0.6 | 0.6 / 0.65 | 0.8 / 0.75 |
| 0.3 | 0.35 / 0.6 | 0.6 / 0.65 | 0.75 / 0.75 | 0.9 / 0.9 |
| 0.35 | 0.5 / 0.55 | 0.75 / 0.7 | 0.9 / 0.8 | 1 / 1 |
| 0.4 | 0.65 / 0.55 | 0.9 / 0.75 | 0.95 / 0.95 | 1 / 1 |
| 0.45 | 0.85 / 0.5 | 1 / 0.8 | 1 / 1 | 1 / 1 |
| 0.5 | 1 / 0.55 | 1 / 1 | 1 / 1 | 1 / 1 |

An old intensity above `0.5` blackened more than the corners. Use `1` and `1` there, the strongest vignette the scale holds.

### Draw a local sky and grade

1. Choose **Entity > Add Environment Region**. Press `U` to shape the courtyard in the Scene view. Click an edge to add a corner and drag it into place.
2. Set **Blend m** to `4`. Set `time_of_day` to `17` and `ambient_scale` to `0.75` in the Inspector. Assign `dusk.volume.json` to the region's `profile`.
3. Move the camera across the boundary. The sun, haze and grading change together over four metres. Set `priority` higher on a smaller region to let it take over inside the courtyard.

## Where to go next

- [Physics, audio and shipping](06-physics-audio-build.md) makes your scene solid and sounding.
- [Build visual effects with VFX Graph](07-vfx-graph.md) authors fire, smoke and water-jet effects and tunes them for Low and Deck.
- [Bring a Blender model into your game](02-blender-models.md) shows how imported materials map to Lit.
- [Post-processing volume stack](../manual/15-renderer.md#post-processing-volume-stack) explains how volumes combine.
- [Light units and exposure](../manual/15-renderer.md#light-units-and-exposure) gives the units and typical values.
- [Shader graph](../manual/21-shadergraph.md) builds and checks a small graph.
- [Weather and sky](../manual/38-weather.md) sets the time of day and fades the weather.
